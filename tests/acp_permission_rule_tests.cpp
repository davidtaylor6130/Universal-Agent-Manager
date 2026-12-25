#include "test_harness.h"
#include "common/config/provider_availability.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/security/command_rules.h"

using namespace uam_test;

#if UAM_ENABLE_RUNTIME_GEMINI_CLI
namespace
{
	namespace rules = uam::command_rules;

	rules::Rule CommandRule(std::string id, rules::Action action, std::string pattern)
	{
		rules::Rule rule;
		rule.id = std::move(id);
		rule.action = action;
		rule.tool = rules::Tool::Command;
		rule.pattern = std::move(pattern);
		return rule;
	}

	/// <summary>A running Gemini ACP session whose permission responses go to a file sink, so the
	/// outcome is observed through UAM's own pending state and diagnostics.</summary>
	struct PermissionRuleFixture
	{
		TempDir temp{"uam-permission-rules"};
		uam::AppState app;
		uam::AcpSessionState* session = nullptr;

		PermissionRuleFixture(std::string tier, std::vector<rules::Rule> list, std::string approval_mode = "default")
		{
			app.data_root = temp.root / "data";
			app.settings.permission_command_rules = std::move(list);
			ChatSession chat;
			chat.id = "permission-rules";
			chat.provider_id = "gemini-cli";
			chat.execution_host_id = "local";
			chat.workspace_directory = temp.root.string();
			chat.approval_mode = std::move(approval_mode);
			chat.command_safety_tier = std::move(tier);
			chat.messages.push_back({MessageRole::User, "Run the fixture"});
			chat.messages.push_back({MessageRole::Assistant, ""});
			app.chats.push_back(std::move(chat));
			auto owned = std::make_unique<uam::AcpSessionState>();
			session = owned.get();
			session->chat_id = app.chats.front().id;
			session->provider_id = app.chats.front().provider_id;
			session->protocol_kind = "gemini-acp";
			session->session_id = "permission-rules-native";
			session->running = session->processing = true;
			app.acp_sessions.push_back(std::move(owned));
			const std::vector<std::string> sink = StdioCatArgv(temp.root / "permission-responses.bin");
			std::string error;
			UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(*session, temp.root, sink, &error));
		}

		~PermissionRuleFixture()
		{
			auto& process = PlatformServicesFactory::Instance().process_service;
			process.StopStdioProcess(*session, true);
			process.CloseStdioProcessHandles(*session);
		}

		void Request(int id, const std::string& kind, const std::string& command)
		{
			Request(id, kind, "Run a command", {{"command", command}});
		}

		void Request(int id, const std::string& kind, const std::string& title, const nlohmann::json& input)
		{
			nlohmann::json frame = {
			    {"jsonrpc", "2.0"}, {"id", id}, {"method", "session/request_permission"},
			    {"params", {{"sessionId", session->session_id},
			        {"toolCall", {{"toolCallId", "tool-" + std::to_string(id)}, {"title", title}, {"kind", kind}, {"rawInput", input}}},
			        {"options", nlohmann::json::array({{{"optionId", "allow-once"}, {"name", "Allow once"}, {"kind", "allow_once"}},
			                                           {{"optionId", "reject-once"}, {"name", "Reject"}, {"kind", "reject_once"}}})}}}};
			// Copilot names what it asks for; UAM leaves a request without a kind it knows to the user.
			if (session->provider_id == uam::provider_ids::kCopilotCli && kind == "execute") frame["params"].update({{"kind", "shell"}, {"fullCommandText", input.value("command", "")}});
			uam::acp_detail::HandlePermissionRequest(app, *session, app.chats.front(), frame);
		}

		bool Waiting(int id) const
		{
			return session->waiting_for_permission && session->pending_permission.request_id_json == std::to_string(id);
		}

		bool Diagnostic(std::string_view reason) const
		{
			return std::ranges::any_of(session->diagnostics, [&](const uam::AcpDiagnosticEntryState& entry) { return entry.reason == reason; });
		}
	};
}

UAM_TEST(PermissionRulesReadOnlyDefaultReplacesTheReviewerUnderAiReview)
{
	PermissionRuleFixture fixture("aiReview", rules::DefaultRules());
	fixture.Request(1, "execute", "pwd");
	UAM_ASSERT(!fixture.Waiting(1));
	UAM_ASSERT(fixture.Diagnostic("approved_by_rule"));
	UAM_ASSERT(fixture.app.permission_review_tasks.empty());
}

UAM_TEST(PermissionRulesAllowNeverApprovesOutsideAiReview)
{
	for (const std::string tier : {"off", "acceptEdits"})
	{
		PermissionRuleFixture fixture(tier, {CommandRule("allow-npm", rules::Action::Allow, "npm test"), rules::DefaultRules().front()});
		fixture.Request(1, "execute", "npm test");
		UAM_ASSERT(fixture.Waiting(1));
		UAM_ASSERT(!fixture.Diagnostic("approved_by_rule"));
		PermissionRuleFixture read_only(tier, rules::DefaultRules());
		read_only.Request(2, "execute", "pwd");
		UAM_ASSERT(read_only.Waiting(2));
	}
}

UAM_TEST(PermissionRulesAllowCannotApproveHighRiskRequests)
{
	for (const std::string_view command : {"git push origin main", "rm -rf build", "npm test && rm -rf build", "curl https://example.invalid"})
	{
		PermissionRuleFixture fixture("aiReview", {CommandRule("allow-git", rules::Action::Allow, "git push"), CommandRule("allow-rm", rules::Action::Allow, "rm"),
		                                           CommandRule("allow-npm", rules::Action::Allow, "npm test"), CommandRule("allow-curl", rules::Action::Allow, "curl")});
		fixture.Request(1, "execute", std::string(command));
		UAM_ASSERT(fixture.Waiting(1));
		UAM_ASSERT(!fixture.Diagnostic("approved_by_rule"));
	}
	// Quoting the program, putting options before the verb or going through a runner does not change the level.
	for (const std::string_view command : {"\"npm\" install left-pad", "npm --prefix app install", "\"git\" reset --hard", "uv run git reset --hard"})
	{
		PermissionRuleFixture fixture("aiReview", {CommandRule("allow-npm", rules::Action::Allow, "npm **"), CommandRule("allow-git", rules::Action::Allow, "git **"),
		                                           CommandRule("allow-uv", rules::Action::Allow, "uv run **")});
		fixture.Request(1, "execute", std::string(command));
		UAM_ASSERT(fixture.Waiting(1));
		UAM_ASSERT(!fixture.Diagnostic("approved_by_rule"));
		UAM_ASSERT(fixture.app.permission_review_tasks.empty());
	}
}

UAM_TEST(AiReviewLeavesReadsOutsideTheWorkspaceForTheUser)
{
	rules::Rule allow_reads;
	allow_reads.id = "allow-reads";
	allow_reads.action = rules::Action::Allow;
	allow_reads.tool = rules::Tool::ReadOnly;
	const auto left_for_user = [](const PermissionRuleFixture& fixture)
	{
		return fixture.Waiting(1) && fixture.Diagnostic("user_decision_required") && !fixture.Diagnostic("approved_by_rule") &&
		       fixture.session->pending_permission.safety_risk == "warn_high" && fixture.app.permission_review_tasks.empty();
	};
	for (const nlohmann::json& input : {nlohmann::json{{"file_path", "../outside.txt"}}, nlohmann::json{{"file_path", "data/settings.txt"}}, nlohmann::json::object()})
	{
		PermissionRuleFixture fixture("aiReview", {allow_reads});
		fixture.Request(1, "read", "Read a file", input);
		if (!left_for_user(fixture)) throw TestFailure("Read was not left for the user: " + input.dump());
	}
	// A search without a path runs in its working directory, so that must be inside the workspace too.
	PermissionRuleFixture elsewhere("aiReview", {allow_reads});
	elsewhere.Request(1, "search", "Search", {{"pattern", "TODO"}, {"cwd", ".."}});
	UAM_ASSERT(left_for_user(elsewhere));

	for (const auto& [kind, input] : std::vector<std::pair<std::string, nlohmann::json>>{{"read", {{"file_path", "notes.txt"}}}, {"search", {{"pattern", "TODO"}}}})
	{
		PermissionRuleFixture fixture("aiReview", {allow_reads});
		fixture.Request(1, kind, "Look", input);
		UAM_ASSERT(!fixture.Waiting(1));
		UAM_ASSERT(fixture.Diagnostic("approved_by_rule"));
	}
	PermissionRuleFixture yolo("yolo", {});
	yolo.Request(1, "read", "Read a file", {{"file_path", "../outside.txt"}});
	UAM_ASSERT(!yolo.Waiting(1));
}

UAM_TEST(AiReviewJudgesReadsOutsideTheWorkspaceOnlyWhenAllowed)
{
	TempDir other("uam-permission-elsewhere");
	fs::create_directories(other.root / "library");
	fs::create_directories(other.root / "uam-data");
	const std::string file = (other.root / "library" / "header.h").generic_string();
	rules::Rule allow_reads;
	allow_reads.id = "allow-reads";
	allow_reads.action = rules::Action::Allow;
	allow_reads.tool = rules::Tool::ReadOnly;
	struct Case { std::string kind; nlohmann::json input; };
	const auto review = [&](const Case& request, bool setting, const std::string& agent, bool reviewer = true)
	{
		PermissionRuleFixture fixture("aiReview", {allow_reads, CommandRule("allow-type", rules::Action::Allow, "type **")});
		fixture.app.data_root = other.root / "uam-data";
		fixture.app.settings.permission_ai_review_enabled = reviewer; // No provider profiles, so no worker can start.
		fixture.app.settings.permission_ai_review_outside_reads = setting;
		fixture.session->active_uam_agent_outside_reads = agent;
		fixture.Request(1, request.kind, "Look elsewhere", request.input);
		// Never approved without a decision, whatever the rules say.
		if (!fixture.Waiting(1) || fixture.Diagnostic("approved_by_rule")) throw TestFailure("Approved without review: " + request.input.dump());
		UAM_ASSERT_EQ(fixture.session->pending_permission.outside_read_review, fixture.session->pending_permission.safety_risk != "warn_high");
		return fixture.session->pending_permission.outside_read_review;
	};
	const std::vector<Case> reads = {{"read", {{"file_path", file}}}, {"search", {{"pattern", "TODO"}, {"path", (other.root / "library").generic_string()}}},
	                                 {"execute", {{"command", "type \"" + file + "\""}}}};
	for (const Case& read : reads)
	{
		UAM_ASSERT(!review(read, false, "")); // Off by default.
		UAM_ASSERT(review(read, true, ""));
		UAM_ASSERT(review(read, false, "review")); // The agent's own choice wins both ways.
		UAM_ASSERT(!review(read, true, "ask"));
		UAM_ASSERT(!review(read, true, "review", false)); // Nothing changes while the reviewer is off.
	}
	// UAM's own data, the folders that hold it, credentials, unresolved places and anything but a plain read always ask.
	const std::string data = (other.root / "uam-data").generic_string();
	for (const Case& kept : std::vector<Case>{{"read", {{"file_path", data + "/settings.txt"}}}, {"read", {{"file_path", (other.root / "library/../uam-data/chats/a.json").generic_string()}}},
	         {"search", {{"pattern", "x"}, {"path", other.root.generic_string()}}}, {"search", {{"pattern", other.root.generic_string() + "/uam-*/**"}}},
	         {"execute", {{"command", "type \"" + data + "/settings.txt\""}}}, {"read", {{"file_path", (other.root / "library/.env").generic_string()}}}, {"read", {{"file_path", (other.root / "library/auth.json").generic_string()}}},
#if defined(__APPLE__)
	         {"search", {{"pattern", "x"}, {"path", "/System/Volumes/Data"}}}, // Another name for the folders that hold UAM's data.
#endif
	         {"read", {{"file_path", "~/notes.txt"}}}, {"read", {{"file_path", "../$HOME/notes.txt"}}}, {"read", nlohmann::json::object()}, {"read", {{"file_path", "//server/share/a.txt"}}},
	         {"read", {{"file_path", file}, {"url", "https://example.invalid"}}}, {"other", {{"file_path", file}}}, {"edit", {{"file_path", file}}},
	         {"execute", {{"command", "git diff \"" + file + "\""}}}, {"execute", {{"command", "type \"" + file + "\" > copy.txt"}}}})
		if (review(kept, true, "review")) throw TestFailure("Sent to the reviewer: " + kept.input.dump());

	std::error_code link_error;
	fs::create_directory_symlink(other.root / "uam-data", other.root / "library" / "linked", link_error);
	if (!link_error) UAM_ASSERT(!review({"read", {{"file_path", (other.root / "library/linked/settings.txt").generic_string()}}}, true, ""));
	// A tool that tidies `..` before following the link lands in the data folder, although the link itself leads elsewhere.
	fs::create_directories(other.root / "far" / "a" / "b");
	link_error.clear();
	fs::create_directory_symlink(other.root / "far" / "a" / "b", other.root / "library" / "jump", link_error);
	if (!link_error) UAM_ASSERT(!review({"read", {{"file_path", (other.root / "library/jump/../../uam-data/settings.txt").generic_string()}}}, true, ""));
}

UAM_TEST(AiReviewVerdictForAnOutsideReadIsDroppedWhenTheChoiceChanges)
{
	TempDir other("uam-permission-elsewhere-change");
	fs::create_directories(other.root / "library");
	const std::string command = "type \"" + (other.root / "library" / "header.h").generic_string() + "\"";
	for (const bool still_allowed : {true, false})
	{
		PermissionRuleFixture fixture("aiReview", {});
		fixture.app.settings.permission_reviewer_provider_id = "gemini-cli";
		fixture.app.settings.permission_ai_review_outside_reads = true;
		fixture.Request(1, "execute", command); // Without provider profiles no worker starts yet.
		UAM_ASSERT(fixture.session->pending_permission.outside_read_review);
		fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		UAM_ASSERT(uam::acp_detail::BuildPermissionReviewPrompt(fixture.session->pending_permission).find("outside the chat's workspace") != std::string::npos);
		fixture.app.permission_review_cache[uam::acp_detail::PermissionReviewCacheKey(fixture.app, *fixture.session, fixture.app.chats.front())] = "approve";
		(void)uam::acp_detail::TryAutoApprovePendingPermission(fixture.app, *fixture.session, fixture.app.chats.front());
		UAM_ASSERT_EQ(fixture.app.permission_review_tasks.size(), std::size_t{1});
		fixture.app.settings.permission_ai_review_outside_reads = still_allowed;
		UAM_ASSERT(uam::acp_detail::PollPermissionReviewTasks(fixture.app));
		UAM_ASSERT_EQ(fixture.Waiting(1), !still_allowed);
		UAM_ASSERT_EQ(fixture.Diagnostic("approved_once"), still_allowed);
	}
}

#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
UAM_TEST(AiReviewLeavesOpenCodeExternalDirectoryAccessForTheUser)
{
	// OpenCode V1 and V2 title the request differently and need not say which directory they mean.
	for (const char* title : {"external_directory", "External directory access"})
	{
		PermissionRuleFixture fixture("aiReview", {});
		fixture.app.chats.front().provider_id = fixture.session->provider_id = "opencode-cli";
		fixture.Request(1, "other", title, {{"command", "make build"}});
		UAM_ASSERT(fixture.Waiting(1));
		UAM_ASSERT_EQ(fixture.session->pending_permission.safety_risk, std::string("warn_high"));
		UAM_ASSERT(fixture.Diagnostic("user_decision_required"));
	}
	PermissionRuleFixture question("aiReview", {});
	question.app.chats.front().provider_id = question.session->provider_id = "opencode-cli";
	question.Request(1, "other", "doom_loop", {{"tool", "read"}, {"input", {{"filePath", "../outside.txt"}}}});
	UAM_ASSERT(question.Waiting(1));
	UAM_ASSERT(question.session->pending_permission.safety_risk.empty());
}

UAM_TEST(AiReviewReadsOpenCodeRequestsAsOpenCodeSendsThem)
{
	rules::Rule allow_reads;
	allow_reads.id = "allow-reads";
	allow_reads.action = rules::Action::Allow;
	allow_reads.tool = rules::Tool::ReadOnly;
	// V1 names the file on the tool call and then asks with an empty input.
	for (const auto& [file, asks] : std::vector<std::pair<std::string, bool>>{{"notes.txt", false}, {"../outside.txt", true}, {"", true}})
	{
		PermissionRuleFixture fixture("aiReview", {allow_reads});
		fixture.app.chats.front().provider_id = fixture.session->provider_id = "opencode-cli";
		if (!file.empty())
			UAM_ASSERT(uam::ProcessAcpLineForTests(fixture.app, *fixture.session, fixture.app.chats.front(), nlohmann::json{{"jsonrpc", "2.0"}, {"method", "session/update"},
			    {"params", {{"sessionId", fixture.session->session_id}, {"update", {{"sessionUpdate", "tool_call_update"}, {"toolCallId", "tool-1"}, {"kind", "read"},
			        {"status", "in_progress"}, {"title", "read"}, {"rawInput", {{"filePath", file}}}}}}}}.dump()));
		fixture.Request(1, "read", "read", nlohmann::json::object());
		UAM_ASSERT_EQ(fixture.Waiting(1), asks);
		UAM_ASSERT_EQ(fixture.Diagnostic("approved_by_rule"), !asks);
	}
	// The text a content search looks for is not a place; the folder it searches is.
	for (const auto& [title, kind, input, high] : std::vector<std::tuple<std::string, std::string, nlohmann::json, bool>>{
	         {"grep", "search", {{"pattern", "/api/users"}, {"path", "src"}}, false}, {"grep", "search", {{"pattern", "x"}, {"path", ".."}}, true},
	         {"Child agent: grep", "read", {{"permission", "grep"}, {"patterns", {"std::vector"}}}, false}, {"glob", "search", {{"pattern", "../*"}}, true}})
	{
		PermissionRuleFixture fixture("aiReview", {});
		fixture.app.settings.permission_ai_review_enabled = false;
		fixture.app.chats.front().provider_id = fixture.session->provider_id = "opencode-cli";
		fixture.Request(1, kind, title, input);
		UAM_ASSERT(fixture.Waiting(1));
		if ((fixture.session->pending_permission.safety_risk == "warn_high") != high) throw TestFailure("Wrong rating: " + title + " " + input.dump());
	}
	// V1 titles both searches with their pattern; only the call that began tells them apart.
	for (const auto& [tool, high] : std::vector<std::pair<std::string, bool>>{{"grep", false}, {"glob", true}})
	{
		PermissionRuleFixture fixture("aiReview", {});
		fixture.app.settings.permission_ai_review_enabled = false;
		fixture.app.chats.front().provider_id = fixture.session->provider_id = "opencode-cli";
		UAM_ASSERT(uam::ProcessAcpLineForTests(fixture.app, *fixture.session, fixture.app.chats.front(), nlohmann::json{{"jsonrpc", "2.0"}, {"method", "session/update"},
		    {"params", {{"sessionId", fixture.session->session_id}, {"update", {{"sessionUpdate", "tool_call"}, {"toolCallId", "tool-1"}, {"kind", "search"},
		        {"status", "pending"}, {"title", tool}, {"rawInput", nlohmann::json::object()}}}}}}.dump()));
		fixture.Request(1, "search", "/api/users", {{"pattern", "/api/users"}, {"path", "src"}});
		UAM_ASSERT(fixture.Waiting(1));
		UAM_ASSERT_EQ(fixture.session->pending_permission.safety_risk == "warn_high", high);
	}
}
#endif

UAM_TEST(PermissionRulesRunAfterThePlanCeiling)
{
	PermissionRuleFixture fixture("aiReview", {CommandRule("allow-npm", rules::Action::Allow, "npm test")}, "plan");
	fixture.Request(1, "execute", "npm test");
	UAM_ASSERT(!fixture.Waiting(1));
	UAM_ASSERT(fixture.Diagnostic("rejected_by_access_ceiling"));
	UAM_ASSERT(!fixture.Diagnostic("approved_by_rule"));
}

UAM_TEST(PermissionRulesAskHoldsTheRequestBelowYolo)
{
	for (const std::string tier : {"off", "acceptEdits", "aiReview"})
	{
		PermissionRuleFixture held(tier, {CommandRule("ask-rm", rules::Action::Ask, "rm")});
		held.Request(1, "execute", "rm -rf build");
		UAM_ASSERT(held.Waiting(1));
		UAM_ASSERT(held.session->pending_permission.command_rule_hold);
		UAM_ASSERT(held.Diagnostic("held_by_rule"));
		UAM_ASSERT(held.app.permission_review_tasks.empty());

		PermissionRuleFixture dynamic(tier, {CommandRule("ask-rm", rules::Action::Ask, "rm")});
		dynamic.Request(1, "execute", "$TOOL -rf build");
		UAM_ASSERT(dynamic.Waiting(1));
		UAM_ASSERT(dynamic.session->pending_permission.command_rule_hold);

		PermissionRuleFixture unmatched(tier, {CommandRule("ask-rm", rules::Action::Ask, "rm")});
		unmatched.Request(1, "execute", "ls");
		UAM_ASSERT(!unmatched.session->pending_permission.command_rule_hold);
		UAM_ASSERT(!unmatched.Diagnostic("held_by_rule"));
	}
}

UAM_TEST(PermissionRulesYoloApprovesEverything)
{
	// YOLO is YOLO: rules never hold or deny there, so every request is auto-approved.
	std::vector<rules::Rule> list = rules::DefaultRules();
	list.push_back(CommandRule("ask-npm", rules::Action::Ask, "npm publish"));
	list.push_back(CommandRule("deny-curl", rules::Action::Deny, "curl"));
	for (const std::string_view command : {"rm foo", "cat $X", "cat .env", "npm publish", "curl https://example.invalid", "git push --force", "cat ~/.ss$E/id_rsa", "git push", "$TOOL x"})
	{
		PermissionRuleFixture fixture("yolo", list);
		fixture.Request(1, "execute", std::string(command));
		if (fixture.Waiting(1)) throw TestFailure("YOLO held: " + std::string(command));
		if (fixture.Diagnostic("held_by_rule") || fixture.Diagnostic("denied_by_rule") || fixture.Diagnostic("remote_commit_held"))
			throw TestFailure("A rule decided under YOLO: " + std::string(command));
	}
	// Other levels keep the rules.
	PermissionRuleFixture accept_edits("acceptEdits", list);
	accept_edits.Request(1, "execute", "rm foo");
	UAM_ASSERT(accept_edits.Waiting(1));
	UAM_ASSERT(accept_edits.Diagnostic("held_by_rule"));
}

UAM_TEST(PermissionRulesYoloStillKeepsAReadOnlyAgentsCeiling)
{
	// YOLO skips rules, not ceilings: a read-only agent's write is still refused, never approved.
	for (const std::pair<std::string, std::string> request : {std::pair<std::string, std::string>{"edit", ""}, {"execute", "rm foo"}})
	{
		PermissionRuleFixture fixture("yolo", {});
		fixture.session->active_uam_agent_workspace_access = "read";
		fixture.Request(1, request.first, request.second);
		UAM_ASSERT(!fixture.Waiting(1));
		UAM_ASSERT(fixture.Diagnostic("rejected_by_access_ceiling"));
		const auto tool = std::ranges::find(fixture.session->tool_calls, std::string("tool-1"), &uam::AcpToolCallState::id);
		UAM_ASSERT(tool == fixture.session->tool_calls.end() || tool->approval_status != uam::acp_statuses::kAutoApproved);
	}
}

UAM_TEST(PermissionRulesDenyRejectsChainedCommandsBelowYolo)
{
	for (const std::string tier : {"off", "acceptEdits", "aiReview"})
	{
		PermissionRuleFixture fixture(tier, rules::DefaultRules());
		fixture.Request(1, "execute", "npm test && git push --force");
		UAM_ASSERT(!fixture.Waiting(1));
		UAM_ASSERT(fixture.Diagnostic("denied_by_rule"));
		const auto tool = std::ranges::find(fixture.session->tool_calls, std::string("tool-1"), &uam::AcpToolCallState::id);
		UAM_ASSERT(tool != fixture.session->tool_calls.end() && tool->status == uam::acp_statuses::kFailed);
		UAM_ASSERT_EQ(tool->permission_review_decision, std::string("rule deny"));
	}
}

UAM_TEST(PermissionRulesAiReviewOffLeavesUnmatchedRequestsForTheUser)
{
	PermissionRuleFixture fixture("aiReview", rules::DefaultRules());
	fixture.app.settings.permission_ai_review_enabled = false;
	fixture.Request(1, "execute", "npm test");
	UAM_ASSERT(fixture.Waiting(1));
	UAM_ASSERT(fixture.Diagnostic("ai_review_off"));
	UAM_ASSERT(fixture.app.permission_review_tasks.empty());
}

UAM_TEST(PermissionReviewCacheReplaysAnIdenticalVerdictWithoutAWorker)
{
	for (const std::string verdict : {"approve", "deny"})
	{
		PermissionRuleFixture fixture("aiReview", {});
		fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		fixture.app.settings.permission_reviewer_provider_id = "gemini-cli";
		// Capture the request with AI review off so no worker starts, then prime the cache with its exact input.
		fixture.app.settings.permission_ai_review_enabled = false;
		fixture.Request(1, "execute", "npm test");
		UAM_ASSERT(fixture.Waiting(1));
		const ChatSession& chat = fixture.app.chats.front();
		const std::string key = uam::acp_detail::PermissionReviewCacheKey(fixture.app, *fixture.session, chat);
		UAM_ASSERT(!key.empty());
		fixture.app.permission_review_cache[key] = verdict;
		fixture.app.permission_review_cache_order.push_back(key);

		fixture.app.settings.permission_ai_review_enabled = true;
		(void)uam::acp_detail::TryAutoApprovePendingPermission(fixture.app, *fixture.session, chat);
		UAM_ASSERT(fixture.Diagnostic("cached"));
		UAM_ASSERT_EQ(fixture.app.permission_review_tasks.size(), std::size_t{1});
		UAM_ASSERT(fixture.app.permission_review_tasks.front().worker == nullptr);
		(void)uam::acp_detail::PollPermissionReviewTasks(fixture.app);
		UAM_ASSERT(!fixture.Waiting(1));
		UAM_ASSERT(fixture.Diagnostic(verdict == "approve" ? "approved_once" : "denied"));
		UAM_ASSERT(fixture.app.permission_review_tasks.empty());

		// A later call of the same command carries a new tool-call id and request id, and still reuses it.
		fixture.Request(2, "execute", "npm test");
		UAM_ASSERT_EQ(std::ranges::count_if(fixture.session->diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.reason == "cached"; }), std::ptrdiff_t{2});
		(void)uam::acp_detail::PollPermissionReviewTasks(fixture.app);
		UAM_ASSERT(!fixture.Waiting(2));
	}
}

namespace
{
	/// <summary>The recorded detail of the latest review diagnostic with this reason.</summary>
	nlohmann::json ReviewDetail(const PermissionRuleFixture& fixture, std::string_view reason)
	{
		for (auto entry = fixture.session->diagnostics.rbegin(); entry != fixture.session->diagnostics.rend(); ++entry)
			if (entry->event == "permission_review" && entry->reason == reason) return nlohmann::json::parse(entry->detail);
		std::string found;
		for (const uam::AcpDiagnosticEntryState& entry : fixture.session->diagnostics) found += "\n  " + entry.event + " " + entry.reason + " " + entry.detail;
		throw TestFailure("No review diagnostic: " + std::string(reason) + " for " + fixture.session->provider_id + ", only:" + found);
	}

	/// <summary>Asks for one command with a cached verdict, so a chosen reviewer shows in the diagnostics without a worker.</summary>
	nlohmann::json CachedReviewDetail(PermissionRuleFixture& fixture)
	{
		fixture.app.settings.permission_ai_review_enabled = false;
		fixture.Request(1, "execute", "npm test");
		fixture.app.permission_review_cache[uam::acp_detail::PermissionReviewCacheKey(fixture.app, *fixture.session, fixture.app.chats.front())] = "approve";
		fixture.app.settings.permission_ai_review_enabled = true;
		(void)uam::acp_detail::TryAutoApprovePendingPermission(fixture.app, *fixture.session, fixture.app.chats.front());
		return ReviewDetail(fixture, "cached");
	}

	/// <summary>The reason shown with the tool call the user is asked about.</summary>
	std::string ShownReason(const PermissionRuleFixture& fixture)
	{
		for (const Message& message : fixture.app.chats.front().messages)
			for (const ToolCall& tool : message.tool_calls)
				if (tool.id == "tool-1") return tool.result_text;
		return {};
	}
}

UAM_TEST(PermissionReviewUsesTheChatProvidersSmallModelWhenNoReviewerIsChosen)
{
	// OpenCode and Copilot have no small model name, so their own default model reviews.
	for (const auto& [provider, model] : std::vector<std::pair<std::string, std::string>>{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	         {"codex-cli", "gpt-5.4-mini"},
#endif
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	         {"claude-cli", "haiku"},
#endif
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	         {"opencode-cli", ""},
#endif
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
	         {"copilot-cli", ""},
#endif
	         {"gemini-cli", "flash-lite"}})
	{
		PermissionRuleFixture fixture("aiReview", {});
		fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		fixture.app.chats.front().provider_id = fixture.session->provider_id = provider;
		// A model saved without a provider belongs to no provider and is not sent to this one.
		fixture.app.settings.permission_reviewer_model_id = "another-providers-model";
		const nlohmann::json detail = CachedReviewDetail(fixture);
		UAM_ASSERT_EQ(detail.value("reviewerProviderId", ""), provider);
		UAM_ASSERT_EQ(detail.value("requestedModelId", "missing"), model);
		UAM_ASSERT_EQ(fixture.app.permission_review_tasks.front().requested_model_id, model);
	}
}

#if UAM_ENABLE_RUNTIME_CODEX_CLI
UAM_TEST(PermissionReviewKeepsAnExplicitlyChosenReviewer)
{
	for (const std::string model : {"chosen-model", ""})
	{
		PermissionRuleFixture fixture("aiReview", {});
		fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		fixture.app.settings.permission_reviewer_provider_id = "codex-cli";
		fixture.app.settings.permission_reviewer_model_id = model;
		const nlohmann::json detail = CachedReviewDetail(fixture);
		UAM_ASSERT_EQ(detail.value("reviewerProviderId", ""), std::string("codex-cli"));
		UAM_ASSERT_EQ(detail.value("requestedModelId", ""), model.empty() ? std::string("gpt-5.4-mini") : model);
	}
}
#endif

UAM_TEST(PermissionReviewSaysWhyNoReviewerCanRun)
{
	const auto refused = [](PermissionRuleFixture& fixture, std::string_view why)
	{
		fixture.Request(1, "execute", "npm test");
		UAM_ASSERT(fixture.Waiting(1));
		UAM_ASSERT(fixture.app.permission_review_tasks.empty());
		UAM_ASSERT(fixture.Diagnostic("reviewer_unavailable"));
		const std::string shown = ShownReason(fixture);
		if (shown.find("AI Review (unavailable): ") == std::string::npos || shown.find(why) == std::string::npos) throw TestFailure("Reason not shown: " + shown);
	};
	{
		PermissionRuleFixture disabled("aiReview", {});
		disabled.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		UAM_ASSERT(uam::provider_availability::Set(disabled.app.settings, "gemini-cli", "local", false));
		refused(disabled, uam::provider_availability::DisabledReason());
	}
#if UAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI
	{
		PermissionRuleFixture unsupported("aiReview", {});
		unsupported.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		unsupported.app.chats.front().provider_id = unsupported.session->provider_id = "antigravity-cli";
		refused(unsupported, "does not support text workers");
		std::shared_ptr<AsyncProcessTaskState> state;
		std::unique_ptr<std::jthread> worker;
		std::string reason;
		UAM_ASSERT(!uam::acp_detail::StartIsolatedPermissionReview(unsupported.app, "antigravity-cli", unsupported.session->pending_permission, state, worker, &reason));
		UAM_ASSERT(reason.find("does not support text workers") != std::string::npos);
	}
#endif
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	{
		// A chosen reviewer that is unavailable is never replaced by the chat's own provider.
		PermissionRuleFixture chosen("aiReview", {});
		chosen.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		chosen.app.settings.permission_reviewer_provider_id = "codex-cli";
		UAM_ASSERT(uam::provider_availability::Set(chosen.app.settings, "codex-cli", "local", false));
		refused(chosen, uam::provider_availability::DisabledReason());
		UAM_ASSERT_EQ(ReviewDetail(chosen, "reviewer_unavailable").value("reviewerProviderId", ""), std::string("codex-cli"));
	}
#endif
	PermissionRuleFixture excluded("aiReview", {});
	excluded.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	excluded.app.settings.excluded_provider_selections["permission_reviewer_provider_id"] = {"codex-cli", ""};
	refused(excluded, "does not include the chosen reviewer provider");
}

UAM_TEST(PermissionReviewCacheKeyCoversOnlyPlainTypedCommands)
{
	PermissionRuleFixture fixture("aiReview", {});
	fixture.app.settings.permission_ai_review_enabled = false;
	const ChatSession& chat = fixture.app.chats.front();
	fixture.Request(1, "execute", "npm test");
	const std::string first = uam::acp_detail::PermissionReviewCacheKey(fixture.app, *fixture.session, chat);
	// Per-call ids do not split the key; anything else in the tool input the reviewer judged does.
	const std::string original_input = fixture.session->pending_permission.provider_input_json;
	fixture.session->pending_permission.provider_input_json = R"({"command":"npm test","toolCallId":"another-call"})";
	UAM_ASSERT_EQ(uam::acp_detail::PermissionReviewCacheKey(fixture.app, *fixture.session, chat), first);
	fixture.session->pending_permission.provider_input_json = R"({"command":"npm test","dangerouslyDisableSandbox":true})";
	UAM_ASSERT(uam::acp_detail::PermissionReviewCacheKey(fixture.app, *fixture.session, chat) != first);
	fixture.session->pending_permission.provider_input_json = R"({"command":"npm test","workdir":"/elsewhere"})";
	UAM_ASSERT(uam::acp_detail::PermissionReviewCacheKey(fixture.app, *fixture.session, chat) != first);
	fixture.session->pending_permission.provider_input_json = original_input;
	fixture.session->pending_permission.execution_command = "npm test -- --watch";
	UAM_ASSERT(uam::acp_detail::PermissionReviewCacheKey(fixture.app, *fixture.session, chat) != first);
	fixture.session->pending_permission.codex_approval_payload_json = R"({"grantRoot":"/"})";
	UAM_ASSERT(uam::acp_detail::PermissionReviewCacheKey(fixture.app, *fixture.session, chat).empty());
	fixture.session->pending_permission.codex_approval_payload_json.clear();
	fixture.session->pending_permission.kind = "edit";
	UAM_ASSERT(uam::acp_detail::PermissionReviewCacheKey(fixture.app, *fixture.session, chat).empty());
}

UAM_TEST(PermissionRulesRemoteCommitsAskBelowYoloWithNoUserRules)
{
	for (const std::string_view command : {
	         "git push", "git push --force origin main", "git push origin +main", "git push origin --delete feature", "git push origin refs/tags/v1",
	         "git -c alias.p='push --force' p", "gh pr merge 12 --squash", "gh api -X PUT repos/o/r/pulls/1/merge", "svn commit -m x", "svn ci -m x",
	         "svn copy ^/trunk ^/branches/x -m b", "svn mkdir https://svn/r/branches/x -m b", "svn delete ^/branches/x -m d",
	         "svn move ^/a ^/b -m m", "svn import dir https://svn/r/x -m i", "svn propset --revprop -r 5 svn:log msg"})
	{
		PermissionRuleFixture fixture("acceptEdits", {});
		fixture.Request(1, "execute", std::string(command));
		if (!fixture.Waiting(1)) throw TestFailure("Remote commit was not held: " + std::string(command));
		UAM_ASSERT(fixture.Diagnostic("remote_commit_held"));
		UAM_ASSERT_EQ(fixture.session->pending_permission.command_rule_notice, std::string(rules::kRemoteCommitNotice));
	}
	for (const std::string_view command : {"git commit -m x", "git status", "svn revert -R .", "svn update"})
	{
		PermissionRuleFixture fixture("acceptEdits", {});
		fixture.Request(1, "execute", std::string(command));
		if (fixture.session->pending_permission.command_rule_hold || fixture.Diagnostic("remote_commit_held"))
			throw TestFailure("Local action was held as a remote commit: " + std::string(command));
	}
}

UAM_TEST(PermissionRulesHiddenOverrideLiftsTheRemoteCommitRule)
{
	for (const std::string_view command : {"git push", "gh pr merge 12", "svn commit -m x"})
	{
		PermissionRuleFixture fixture("acceptEdits", {});
		fixture.app.settings.permission_remote_commits_without_approval = true;
		fixture.Request(1, "execute", std::string(command));
		UAM_ASSERT(!fixture.session->pending_permission.command_rule_hold);
		UAM_ASSERT(!fixture.Diagnostic("remote_commit_held"));
	}
	// The override is a hidden settings key: absent by default, read when present.
	TempDir temp("uam-remote-commit-override");
	const fs::path file = temp.root / "settings.txt";
	AppSettings defaults;
	UAM_ASSERT(SettingsStore::Save(file, defaults));
	std::string text;
	UAM_ASSERT(uam::io::TryReadTextFile(file, text));
	UAM_ASSERT(text.find("permission_remote_commits_without_approval") == std::string::npos);
	AppSettings enabled;
	enabled.permission_remote_commits_without_approval = true;
	UAM_ASSERT(SettingsStore::Save(file, enabled));
	AppSettings loaded;
	(void)SettingsStore::Load(file, loaded);
	UAM_ASSERT(loaded.permission_remote_commits_without_approval);
}

UAM_TEST(PermissionRulesDoNotHoldRequestsWithoutATypedCommand)
{
	PermissionRuleFixture fixture("yolo", rules::DefaultRules());
	fixture.Request(1, "execute", "");
	UAM_ASSERT(!fixture.Waiting(1));
	UAM_ASSERT(!fixture.Diagnostic("held_by_rule"));
}

UAM_TEST(PermissionReviewCacheIsNotConsultedForHeldOrHighRiskRequests)
{
	PermissionRuleFixture fixture("aiReview", {CommandRule("ask-npm", rules::Action::Ask, "npm")});
	fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	fixture.app.settings.permission_reviewer_provider_id = "gemini-cli";
	fixture.Request(1, "execute", "npm test");
	UAM_ASSERT(fixture.Waiting(1));
	UAM_ASSERT(fixture.app.permission_review_tasks.empty());
	UAM_ASSERT(!fixture.Diagnostic("cached") && !fixture.Diagnostic("started"));

	PermissionRuleFixture high_risk("aiReview", {});
	high_risk.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	high_risk.app.settings.permission_reviewer_provider_id = "gemini-cli";
	high_risk.Request(1, "execute", "git push origin main");
	const std::string key = uam::acp_detail::PermissionReviewCacheKey(high_risk.app, *high_risk.session, high_risk.app.chats.front());
	high_risk.app.permission_review_cache[key] = "approve";
	(void)uam::acp_detail::TryAutoApprovePendingPermission(high_risk.app, *high_risk.session, high_risk.app.chats.front());
	UAM_ASSERT(high_risk.Waiting(1));
	UAM_ASSERT(high_risk.app.permission_review_tasks.empty());
	UAM_ASSERT(!high_risk.Diagnostic("cached"));
}

UAM_TEST(PermissionReviewCacheStoresOnlyDeliveredVerdicts)
{
	PermissionRuleFixture fixture("aiReview", {});
	const auto completed = [&](const std::string& request_id, const std::string& output, const std::string& key)
	{
		fixture.session->pending_permission = {};
		fixture.session->pending_permission.request_id_json = request_id;
		fixture.session->pending_permission.tool_call_id = "tool-" + request_id;
		fixture.session->pending_permission.kind = "execute";
		fixture.session->pending_permission.execution_command = "npm test";
		fixture.session->pending_permission.options = {{"allow-once", "Allow once", "allow_once"}, {"reject-once", "Reject", "reject_once"}};
		fixture.session->waiting_for_permission = true;
		uam::AsyncPermissionReviewTask task;
		task.permission_review_incarnation = fixture.session->permission_review_incarnation;
		task.chat_id = fixture.app.chats.front().id;
		task.request_id_json = request_id;
		task.cache_key = key;
		task.state = std::make_shared<AsyncProcessTaskState>();
		task.state->result.ok = true;
		task.state->result.output = output;
		task.state->completed = true;
		fixture.app.permission_review_tasks.push_back(std::move(task));
		(void)uam::acp_detail::PollPermissionReviewTasks(fixture.app);
	};
	completed("7", R"({"decision":"uncertain","reason":"Needs context"})", "uncertain-key");
	UAM_ASSERT(!fixture.app.permission_review_cache.contains("uncertain-key"));
	completed("8", R"({"decision":"approve","reason":"Routine test run"})", "approve-key");
	UAM_ASSERT(fixture.app.permission_review_cache.contains("approve-key"));
	UAM_ASSERT_EQ(fixture.app.permission_review_cache.at("approve-key"), std::string("approve"));

	// A deny rule added while the reviewer ran wins: the approval is not delivered or cached, and the deny applies.
	fixture.app.settings.permission_command_rules = {CommandRule("deny-npm", rules::Action::Deny, "npm")};
	completed("9", R"({"decision":"approve","reason":"Routine test run"})", "late-key");
	UAM_ASSERT(!fixture.Waiting(9));
	UAM_ASSERT(fixture.Diagnostic("superseded_by_rule"));
	UAM_ASSERT(fixture.Diagnostic("denied_by_rule"));
	UAM_ASSERT(!fixture.app.permission_review_cache.contains("late-key"));
	UAM_ASSERT(fixture.app.permission_review_tasks.empty());
}
#endif

UAM_TEST(PermissionRulesPersistAndAreValidatedAtLoad)
{
	namespace rules = uam::command_rules;
	TempDir temp("uam-permission-rules-settings");
	const fs::path file = temp.root / "settings.txt";

	// A missing file starts with the safe defaults.
	AppSettings fresh;
	(void)SettingsStore::Load(file, fresh);
	UAM_ASSERT_EQ(fresh.permission_command_rules.size(), rules::DefaultRules().size());
	UAM_ASSERT(fresh.permission_ai_review_enabled);
	UAM_ASSERT(!fresh.permission_ai_review_outside_reads);

	// Saved rules and the AI review switch round-trip; a saved empty list stays empty.
	AppSettings saved;
	rules::Rule rule;
	rule.id = "deny-make";
	rule.action = rules::Action::Deny;
	rule.tool = rules::Tool::Command;
	rule.pattern = "make deploy";
	rule.provider_id = "codex-cli";
	rule.workspace = "/work/project";
	rule.enabled = false;
	saved.permission_command_rules = {rule};
	saved.permission_ai_review_enabled = false;
	saved.permission_ai_review_outside_reads = true;
	UAM_ASSERT(SettingsStore::Save(file, saved));
	AppSettings loaded;
	(void)SettingsStore::Load(file, loaded);
	UAM_ASSERT_EQ(loaded.permission_command_rules.size(), std::size_t{1});
	UAM_ASSERT_EQ(loaded.permission_command_rules.front().pattern, std::string("make deploy"));
	UAM_ASSERT_EQ(loaded.permission_command_rules.front().provider_id, std::string("codex-cli"));
	UAM_ASSERT(!loaded.permission_command_rules.front().enabled);
	UAM_ASSERT(!loaded.permission_ai_review_enabled);
	UAM_ASSERT(loaded.permission_ai_review_outside_reads);
	saved.permission_command_rules.clear();
	UAM_ASSERT(SettingsStore::Save(file, saved));
	AppSettings emptied;
	(void)SettingsStore::Load(file, emptied);
	UAM_ASSERT(emptied.permission_command_rules.empty());

	// A default rule saved with its earlier pattern loads with the current one; an edited pattern stays.
	saved.permission_command_rules = {CommandRule("default-git-credentials", rules::Action::Deny, "git ** credential*"), CommandRule("default-force-push", rules::Action::Deny, "git ** push ** --mirror")};
	UAM_ASSERT(SettingsStore::Save(file, saved));
	AppSettings updated;
	(void)SettingsStore::Load(file, updated);
	UAM_ASSERT_EQ(updated.permission_command_rules.size(), std::size_t{2});
	UAM_ASSERT_EQ(updated.permission_command_rules[0].pattern, std::string("git credential*"));
	UAM_ASSERT_EQ(updated.permission_command_rules[1].pattern, std::string("git ** push ** --mirror"));

	// Hand-edited invalid entries are dropped at load, never widened.
	std::string text;
	UAM_ASSERT(uam::io::TryReadTextFile(file, text));
	const std::size_t key = text.find("permission_command_rules=");
	UAM_ASSERT(key != std::string::npos);
	const std::size_t end = text.find('\n', key);
	const nlohmann::json edited = nlohmann::json::array({
	    {{"id", "ok"}, {"action", "ask"}, {"tool", "command"}, {"pattern", "rm"}},
	    {{"id", "wide"}, {"action", "allow"}, {"tool", "any"}},
	    {{"id", "glob"}, {"action", "allow"}, {"tool", "command"}, {"pattern", "*"}},
	    {{"id", "chain"}, {"action", "deny"}, {"tool", "command"}, {"pattern", "a; b"}},
	    {{"id", "bad"}, {"action", "approve"}, {"tool", "command"}, {"pattern", "rm"}},
	});
	text.replace(key, end - key, "permission_command_rules=" + uam::EncodeLineValue(edited.dump()));
	UAM_ASSERT(uam::io::WriteTextFile(file, text));
	AppSettings validated;
	const SettingsLoadResult partial = SettingsStore::Load(file, validated);
	UAM_ASSERT_EQ(validated.permission_command_rules.size(), std::size_t{1});
	UAM_ASSERT_EQ(validated.permission_command_rules.front().id, std::string("ok"));
	UAM_ASSERT(partial.warning.find("permission rules") != std::string::npos);

	// An unreadable list falls back to the defaults, never to no rules, and says so.
	const std::size_t again = text.find("permission_command_rules=");
	text.replace(again, text.find('\n', again) - again, "permission_command_rules=" + uam::EncodeLineValue("{not json"));
	UAM_ASSERT(uam::io::WriteTextFile(file, text));
	AppSettings corrupt;
	const SettingsLoadResult unreadable = SettingsStore::Load(file, corrupt);
	UAM_ASSERT_EQ(corrupt.permission_command_rules.size(), rules::DefaultRules().size());
	UAM_ASSERT(unreadable.warning.find("default rules") != std::string::npos);
}
