#include "test_harness.h"
#include "injected_acp_input.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/secrets/secret_redactor.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/log_redaction.h"
#include "common/utils/stage_timing_summary.h"
#include "common/utils/time_utils.h"

using namespace uam_test;

namespace
{
	std::string StampDaysAgo(std::chrono::system_clock::time_point now, int days)
	{
		const std::time_t when = std::chrono::system_clock::to_time_t(now - std::chrono::hours(24) * days);
		return uam::time::detail::FormatTimestamp(uam::time::detail::UtcTimeSnapshot(when), uam::time::kIsoUtcTimestampFormat);
	}

	// Collects what a test's own log file receives; StopFileLog also runs when an assertion fails first.
	struct CapturedLog
	{
		TempDir temp{"uam-captured-log"};
		CapturedLog()
		{
			std::string error;
			UAM_ASSERT(uam::diagnostics::StartFileLog(temp.root / "uam.log", error, 0));
		}
		~CapturedLog() { uam::diagnostics::StopFileLog(); }
		std::string Text()
		{
			uam::diagnostics::FlushFileLog();
			return uam::io::ReadTextFile(temp.root / "uam.log");
		}
	};

	std::vector<std::chrono::milliseconds> Stages(int first, int second)
	{
		return {std::chrono::milliseconds(first), std::chrono::milliseconds(second)};
	}
}

UAM_TEST(DiagnosticAuditLogExpiresByAgeAndKeepsDeletionLines)
{
	TempDir temp("uam-audit-age");
	const auto now = std::chrono::system_clock::now();
	const fs::path audit = temp.root / "uam-audit.log";
	UAM_ASSERT(uam::io::WriteTextFile(audit,
	    StampDaysAgo(now, 200) + " Chat storage delete: reason=user_deletion, chat_id=expired-chat, primary=removed, backup=removed, result=ok\n" +
	    StampDaysAgo(now, 10) + " Chat storage delete: reason=user_deletion, chat_id=recent-chat, primary=removed, backup=absent, result=ok\n" +
	    "torn fragment without a stamp"));
	std::string error;
	UAM_ASSERT(uam::diagnostics::StartFileLog(temp.root / "uam.log", error, 0));
	struct StopLog { ~StopLog() { uam::diagnostics::StopFileLog(); } } stop_log; // A failed assertion must not leak the global log.
	UAM_ASSERT(uam::diagnostics::StartAuditLog(audit, error, 90));
	UAM_ASSERT(!uam::diagnostics::StartAuditLog(audit, error, 90)); // One audit owner per file log.
	uam::diagnostics::WriteAudit("Chat storage delete: reason=create_rollback, chat_id=new-chat, primary=removed, backup=absent, result=ok");
	for (int line = 0; line < 50; ++line) uam::diagnostics::Write("[performance] ordinary noise " + std::to_string(line));
	uam::diagnostics::FlushFileLog();
	const std::string open_text = uam::io::ReadTextFile(audit);
	UAM_ASSERT(!uam::strings::Contains(open_text, "expired-chat"));
	UAM_ASSERT(!uam::strings::Contains(open_text, "torn fragment"));
	UAM_ASSERT(uam::strings::Contains(open_text, "recent-chat"));
	UAM_ASSERT(uam::strings::Contains(open_text, "Audit log opened: retention_days=90"));
	UAM_ASSERT(uam::strings::Contains(open_text, "chat_id=new-chat"));
	UAM_ASSERT(!uam::strings::Contains(open_text, "ordinary noise"));
	uam::diagnostics::StopFileLog();
	const std::string closed_text = uam::io::ReadTextFile(audit);
	UAM_ASSERT(closed_text.find("chat_id=new-chat") < closed_text.find("Audit log closed"));
	// The ordinary log keeps the same line beside its surrounding context.
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(temp.root / "uam.log"), "chat_id=new-chat"));
	UAM_ASSERT(!fs::exists(temp.root / "uam-audit.log.tmp"));
}

UAM_TEST(DiagnosticAuditLogRefusesUnsafePathsAndNeedsFileLog)
{
	TempDir temp("uam-audit-path");
	std::string error;
	UAM_ASSERT(!uam::diagnostics::StartAuditLog(temp.root / "uam-audit.log", error));
	UAM_ASSERT(!error.empty());
	uam::diagnostics::WriteAudit("Chat storage delete: reason=user_deletion, chat_id=no-audit-file"); // stderr only, no crash.
	UAM_ASSERT(uam::diagnostics::StartFileLog(temp.root / "uam.log", error, 0));
	struct StopLog { ~StopLog() { uam::diagnostics::StopFileLog(); } } stop_log;
	fs::create_directories(temp.root / "audit-dir");
	UAM_ASSERT(!uam::diagnostics::StartAuditLog(temp.root / "audit-dir", error));
	UAM_ASSERT(!uam::diagnostics::StartAuditLog(temp.root / "uam-audit.log", error, 0));
	uam::diagnostics::WriteAudit("Chat storage delete: reason=user_deletion, chat_id=diagnostic-only");
	uam::diagnostics::StopFileLog();
	UAM_ASSERT(!fs::exists(temp.root / "uam-audit.log"));
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(temp.root / "uam.log"), "chat_id=diagnostic-only"));
}

UAM_TEST(DiagnosticAuditLogKeepsAppendingWhenCompactionFails)
{
	TempDir temp("uam-audit-locked");
	const auto now = std::chrono::system_clock::now();
	const fs::path audit = temp.root / "uam-audit.log";
	UAM_ASSERT(uam::io::WriteTextFile(audit, StampDaysAgo(now, 200) + " Chat storage delete: reason=user_deletion, chat_id=expired-chat\n"));
	fs::create_directories(temp.root / "uam-audit.log.tmp"); // The rewrite cannot stage its replacement.
	std::string error;
	UAM_ASSERT(uam::diagnostics::StartFileLog(temp.root / "uam.log", error, 0));
	struct StopLog { ~StopLog() { uam::diagnostics::StopFileLog(); } } stop_log;
	UAM_ASSERT(uam::diagnostics::StartAuditLog(audit, error, 90));
	uam::diagnostics::WriteAudit("Chat storage delete: reason=user_deletion, chat_id=kept-while-locked");
	uam::diagnostics::FlushFileLog();
	const std::string text = uam::io::ReadTextFile(audit);
	UAM_ASSERT(uam::strings::Contains(text, "chat_id=expired-chat")); // Not compacted...
	UAM_ASSERT(uam::strings::Contains(text, "chat_id=kept-while-locked")); // ...but still written.
	UAM_ASSERT(fs::is_directory(temp.root / "uam-audit.log.tmp"));
}

namespace
{
	struct RotationSeam
	{
		RotationSeam(bool fail, std::chrono::milliseconds delay) { uam::diagnostics::SetRotationForTests(fail, delay); }
		~RotationSeam() { uam::diagnostics::SetRotationForTests(false, std::chrono::minutes(1)); }
	};

	void WriteDiagnosticMebibytes(int count)
	{
		const std::string body(8 * 1024, 'x');
		for (int line = 0; line < count * 128; ++line)
		{
			uam::diagnostics::Write(body);
			if (line % 32 == 31) uam::diagnostics::FlushFileLog(); // Stay below the queue limit.
		}
		uam::diagnostics::FlushFileLog();
	}
}

UAM_TEST(DiagnosticLogKeepsWritingAndKeepsItsBackupWhileRotationFails)
{
	TempDir temp("uam-log-held");
	const fs::path log = temp.root / "uam.log";
	const fs::path backup = temp.root / "uam.log.1";
	UAM_ASSERT(uam::io::WriteTextFile(backup, "previous backup\n"));
	RotationSeam held(true, std::chrono::hours(1));
	std::string error;
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error, 0));
	struct StopLog { ~StopLog() { uam::diagnostics::StopFileLog(); } } stop_log;
	WriteDiagnosticMebibytes(6);
	uam::diagnostics::Write("written while the backup is held");
	uam::diagnostics::FlushFileLog();
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(log), "written while the backup is held"));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(backup), std::string("previous backup\n"));
	WriteDiagnosticMebibytes(6); // A log that never rotates still has a limit.
	UAM_ASSERT(fs::file_size(log) <= 2 * uam::diagnostics::kMaxFileBytes);
	uam::diagnostics::StopFileLog();

	// The next start appends to the oversized log rather than giving up on the file, and rotates once it can.
	uam::diagnostics::SetRotationForTests(true, std::chrono::milliseconds(0));
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error, 0));
	uam::diagnostics::SetRotationForTests(false, std::chrono::milliseconds(0));
	uam::diagnostics::Write("written after the backup was released");
	uam::diagnostics::FlushFileLog();
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(log), "written after the backup was released"));
	UAM_ASSERT(fs::file_size(log) < 1024);
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(backup), "written while the backup is held"));
}

UAM_TEST(DiagnosticLogResumesAfterItsFileBecomesUsableAgain)
{
	TempDir temp("uam-log-resume");
	const fs::path log = temp.root / "uam.log";
	fs::create_directories(temp.root / "uam.log.1"); // Never replaced, so the log has to stop at its limit.
	RotationSeam retry(false, std::chrono::milliseconds(0));
	std::string error;
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error, 0));
	struct StopLog { ~StopLog() { uam::diagnostics::StopFileLog(); } } stop_log;
	WriteDiagnosticMebibytes(6);
	UAM_ASSERT(fs::file_size(log) <= uam::diagnostics::kMaxFileBytes);
	fs::remove(temp.root / "uam.log.1");
	uam::diagnostics::Write("written after recovery");
	uam::diagnostics::FlushFileLog();
	const std::string text = uam::io::ReadTextFile(log);
	UAM_ASSERT(uam::strings::Contains(text, "Diagnostic file logging resumed; about "));
	UAM_ASSERT(uam::strings::Contains(text, "written after recovery"));
}

UAM_TEST(DiagnosticAuditTextCompactionDropsOldestToFitCap)
{
	const auto now = std::chrono::system_clock::now();
	std::string text;
	for (int day = 120; day >= 0; day -= 10) text += StampDaysAgo(now, day) + " audit line " + std::to_string(day) + "\n";
	const std::string aged = uam::diagnostics::CompactAuditText(text, now, 30, 1024 * 1024);
	UAM_ASSERT(!uam::strings::Contains(aged, "audit line 40\n"));
	UAM_ASSERT(uam::strings::Contains(aged, "audit line 30\n") || uam::strings::Contains(aged, "audit line 20\n"));
	UAM_ASSERT(uam::strings::Contains(aged, "audit line 0\n"));
	const std::size_t line_bytes = (StampDaysAgo(now, 0) + " audit line 0\n").size();
	const std::string capped = uam::diagnostics::CompactAuditText(text, now, 365, line_bytes * 2 + 4);
	UAM_ASSERT(capped.size() <= line_bytes * 2 + 4);
	UAM_ASSERT(uam::strings::Contains(capped, "audit line 0\n") && uam::strings::Contains(capped, "audit line 10\n"));
	UAM_ASSERT(!uam::strings::Contains(capped, "audit line 20\n"));
}

UAM_TEST(PollTimingSummaryReplacesPerTickLinesWithWindowPercentiles)
{
	using Clock = uam::diagnostics::StageTimingSummary::Clock;
	uam::diagnostics::StageTimingSummaryOptions options;
	options.window = std::chrono::seconds(300);
	uam::diagnostics::StageTimingSummary summary("PollTick", {"runtimes", "push"}, options);
	Clock::time_point now = Clock::now();
	std::vector<std::string> lines;
	const auto record = [&](int runtimes, int push)
	{
		for (std::string& line : summary.Record(now, std::chrono::milliseconds(runtimes + push), Stages(runtimes, push))) lines.push_back(std::move(line));
		now += std::chrono::seconds(1);
	};
	// The old writer logged a line for any tick of 50 ms or more every 5 s; these stay silent until the window ends.
	for (int tick = 0; tick < 100; ++tick) record(tick % 5 == 0 ? 70 : 3, 1);
	UAM_ASSERT(lines.empty());
	record(290, 20); // A tick past the individual threshold is still written on its own.
	UAM_ASSERT_EQ(lines.size(), std::size_t{1});
	UAM_ASSERT(uam::strings::Contains(lines[0], "[performance] PollTick took 310 ms; stages=runtimes:290,push:20 ms."));
	record(400, 0); // ...at most once per interval.
	UAM_ASSERT_EQ(lines.size(), std::size_t{1});
	for (int tick = 0; tick < 200; ++tick) record(3, 1);
	UAM_ASSERT_EQ(lines.size(), std::size_t{2});
	UAM_ASSERT(uam::strings::Contains(lines[1], "[performance] PollTick summary over 300 s: samples=300 slow(>=50ms)=22;"));
	UAM_ASSERT(uam::strings::Contains(lines[1], "total=4/80/400"));
	UAM_ASSERT(uam::strings::Contains(lines[1], "runtimes:3/80/400"));
	UAM_ASSERT(uam::strings::Contains(lines[1], "push:1/1/20"));
	// A window without one slow tick writes nothing at all.
	for (int tick = 0; tick < 400; ++tick) record(3, 0);
	UAM_ASSERT_EQ(lines.size(), std::size_t{2});
	UAM_ASSERT(!summary.Flush(now).has_value());
}

UAM_TEST(ModelDiscoveryAcpDiagnosticsKeepFailuresOnly)
{
	uam::AcpSessionState session;
	uam::AcpDiagnosticEntryState sent;
	sent.event = "write";
	sent.reason = "sent";
	uam::AcpDiagnosticEntryState result;
	result.event = "response";
	result.reason = "jsonrpc_result";
	uam::AcpDiagnosticEntryState failure;
	failure.event = "response";
	failure.reason = "jsonrpc_error";
	uam::AcpDiagnosticEntryState crashed;
	crashed.event = "process_exit";
	crashed.reason = "idle";
	crashed.has_code = true;
	crashed.code = 1;
	UAM_ASSERT(uam::acp_detail::ShouldWriteAcpDiagnosticLogLine(session, sent));
	UAM_ASSERT(uam::acp_detail::ShouldWriteAcpDiagnosticLogLine(session, result));
	for (const bool ephemeral : {false, true})
	{
		session.model_discovery_only = !ephemeral;
		session.ephemeral_model_discovery = ephemeral;
		UAM_ASSERT(!uam::acp_detail::ShouldWriteAcpDiagnosticLogLine(session, sent));
		UAM_ASSERT(!uam::acp_detail::ShouldWriteAcpDiagnosticLogLine(session, result));
		UAM_ASSERT(uam::acp_detail::ShouldWriteAcpDiagnosticLogLine(session, failure));
		UAM_ASSERT(uam::acp_detail::ShouldWriteAcpDiagnosticLogLine(session, crashed));
	}
}

UAM_TEST(DiagnosticLogDescribesPayloadsAndKeepsIdentifiers)
{
	CapturedLog log;
	const std::string payload = R"({"id":7,"method":"item/started","params":{"threadId":"thread-1","item":{"id":"item-1","type":"agentMessage","text":"private sentence"},"What is your name?":"private name"}})";
	uam::diagnostics::Write("[new caller] Unexpected message: " + payload);
	uam::diagnostics::Write("[new caller] Cut message: " + payload.substr(0, payload.size() - 40));
	uam::diagnostics::Write("[new caller] Message tail: " + payload.substr(40));
	uam::diagnostics::Write("[new caller] Quoted: " + nlohmann::json(payload).dump());
	for (const std::string part : {R"("text": "private sentence", "role": "user" })", R"('text': 'private sentence', 'role': 'user'})", R"(["private one", "private two"])", R"([["private answer"]])"})
		uam::diagnostics::Write("[new caller] code=5 method=x " + part);
	const std::string deep(20000, '[');
	uam::diagnostics::Write("[new caller] Deep: {\"a\":" + deep + std::string(20000, ']') + "}");
	uam::diagnostics::Write("[new caller] Printed object: { name: 'APIError', prompt: 'private sentence' } code=17");
	for (const std::string invalid : {R"({"text":"private sentence"} trailing)", "{\"text\":\"private sentence\n\"}"})
	{
		std::string refusal;
		try { refusal = nlohmann::json::parse(invalid).dump(); }
		catch (const std::exception& error) { refusal = error.what(); }
		uam::diagnostics::Write("[new caller] " + refusal);
	}
	const std::string written = log.Text();
	UAM_ASSERT(!uam::strings::Contains(written, "private"));
	UAM_ASSERT(!uam::strings::Contains(written, "What is your name"));
	UAM_ASSERT(uam::strings::Contains(written, "Unexpected message: (bytes=" + std::to_string(payload.size()) + " id=7 method=item/started params.item.id=item-1 params.item.type=agentMessage params.threadId=thread-1)"));
	UAM_ASSERT(uam::strings::Contains(written, "code=17"));
	UAM_ASSERT(uam::strings::Contains(written, "[new caller] code=5 method=x [44 bytes of data]"));
	UAM_ASSERT(uam::strings::Contains(written, "[new caller] code=5 method=x (bytes=29 entries=2)"));
	UAM_ASSERT(uam::strings::Contains(written, "Deep: [40006 bytes of data]"));
	// Variable names stay readable whichever way the list was spaced, and so does the rest of the line.
	UAM_ASSERT_EQ(uam::log_redaction::Text(R"(cwd=/repo, argv=codex -c mcp_servers.docs.env_vars=["A","B"] -c enabled_tools=["a","b"] app-server, nativeSessionId=n1)"),
	    std::string(R"(cwd=/repo, argv=codex -c mcp_servers.docs.env_vars=["A", "B"] -c enabled_tools=(bytes=9 entries=2) app-server, nativeSessionId=n1)"));
	UAM_ASSERT(uam::strings::Contains(written, "[json.exception.parse_error.101]"));
}

UAM_TEST(DiagnosticLogMasksCredentialsAndLeavesOrdinaryLines)
{
	const std::vector<std::pair<std::string, std::string>> masked{
	    {"Authorization: Bearer abc.def-123 for request", "Authorization: [credential]"},
	    {"server refused --api-key s3cretvalue --region eu", "server refused --api-key [credential] --region eu"},
	    {"DOCS_ACCESS_TOKEN=s3cretvalue exit=1", "DOCS_ACCESS_TOKEN=[credential] exit=1"},
	    {R"(password: "two words" rejected)", R"(password: "[credential]" rejected)"},
	    {"GET https://user:pw@host.example/mcp?key=s3cretvalue failed (401)", "GET https://[credential]@host.example/mcp?... failed (401)"},
	    {"rejected key sk-proj-0123456789abcdef.", "rejected key [credential]"},
	    {"UAM_REMOTE_STOP_OUTCOME 0123456789abcdef stopped", "UAM_REMOTE_STOP_OUTCOME [credential] stopped"},
	};
	for (const auto& [line, expected] : masked)
	{
		UAM_ASSERT_EQ(uam::log_redaction::Text(line), expected);
		UAM_ASSERT_EQ(uam::log_redaction::Text(expected), expected);
	}
	for (const std::string line : {
	         "[acp-diag] event=response reason=jsonrpc_error chat_id=chat-1 method=session/prompt request_id=5 code=-32603 message=\"Internal error\" t=2026-12-22T10:00:00Z",
	         "[frontend] [UI startup] Initial state loaded through the native bridge.",
	         "[performance] poll window p95=12 ms max=40 ms [{slow} stage]",
	         "cwd=C:\\Users\\me\\repo, argv=codex -c mcp_servers.docs.env_vars=[\"DOCS_TOKEN\", \"DOCS_REGION\"] app-server",
	         "Basic authentication is not supported; input_tokens=120",
	         "token=[redacted secret] was refused",
	         "Storage delete: reason=user_deletion, chat_id=chat-1, result=ok"})
		UAM_ASSERT_EQ(uam::log_redaction::Text(line), std::string(line));
}

UAM_TEST(DiagnosticLogKeepsOnlyTheFailureLinesOfProcessOutput)
{
	CapturedLog log;
	uam::AcpSessionState session;
	session.chat_id = "chat-stderr";
	uam::acp_detail::AppendAcpDiagnostic(session, "process_exit", "active_turn", "", "", true, 1, "",
	    "exit_code=1\nstderr_tail=Draft: my private sentence\nError: connect ECONNREFUSED 127.0.0.1:443\n{\"prompt\":\"private text\"}\npending_requests=5:session/prompt");
	const std::string written = log.Text();
	UAM_ASSERT(uam::strings::Contains(written, "exit_code=1 stderr_tail=Error: connect ECONNREFUSED 127.0.0.1:443 [2 other lines] pending_requests=5:session/prompt"));
	UAM_ASSERT(!uam::strings::Contains(written, "private"));
	// The chat's own error details keep the complete text.
	UAM_ASSERT(uam::strings::Contains(session.diagnostics.back().detail, "my private sentence"));
}

UAM_TEST(DiagnosticLogMeasuresProviderLinesThatAreNotMessages)
{
	for (const std::string line : {"Here is your private reply text", R"("text": "private sentence",)", R"("private bare string")", R"(["private entry"])"})
	{
		CapturedLog log;
		uam::AppState app;
		app.data_root = log.temp.root / "data";
		ChatSession chat;
		chat.id = "chat-plain-line";
		chat.provider_id = "gemini-cli";
		app.chats.push_back(chat);
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "gemini-acp";
		session.running = session.initialized = true;
		(void)uam::ProcessAcpLineForTests(app, session, app.chats.front(), line);
		const std::string written = log.Text();
		UAM_ASSERT(uam::strings::Contains(written, "chat-plain-line"));
		UAM_ASSERT(!uam::strings::Contains(written, "private"));
		if (!line.starts_with('[')) UAM_ASSERT(uam::strings::Contains(written, "detail=\"" + std::to_string(line.size()) + " bytes\""));
	}
}

UAM_TEST(DiagnosticLogSummarisesResumedConversationsForEveryProvider)
{
	struct Case { const char* provider; const char* protocol; const char* method; const char* result; const char* shown; };
	const Case cases[] = {
	    {"codex-cli", "codex-app-server", "thread/resume",
	        R"({"thread":{"id":"01a0728e-38ac-7452-bbdb-50f6561e0039","preview":"private first prompt","turns":[{"id":"t1","items":[{"type":"userMessage","text":"private typed text"}]},{"id":"t2","items":[]}]},"model":"gpt-5.2-codex","approvalsReviewer":"user","sandbox":{"type":"workspaceWrite","writableRoots":["/private/root"]}})",
	        "approvalsReviewer=user model=gpt-5.2-codex sandbox.type=workspaceWrite thread.id=01a0728e-38ac-7452-bbdb-50f6561e0039 thread.turns=2"},
	    {"gemini-cli", "gemini-acp", "session/load",
	        R"({"sessionId":"session-9","models":{"currentModelId":"gemini-3-pro","availableModels":[{"modelId":"gemini-3-pro","name":"private name"}]},"history":["private reply"],"_meta":{"title":"private title"}})",
	        "models.availableModels=1 models.currentModelId=gemini-3-pro sessionId=session-9"},
	};
	for (const Case& item : cases)
	{
		CapturedLog log;
		uam::AppState app;
		app.data_root = log.temp.root / "data";
		ChatSession chat;
		chat.id = "chat-resumed";
		chat.provider_id = item.provider;
		chat.native_session_id = "01a0728e-38ac-7452-bbdb-50f6561e0039";
		app.chats.push_back(chat);
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = item.protocol;
		session.running = session.initialized = true;
		session.session_setup_request_id = 7;
		session.pending_request_methods[7] = item.method;
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), std::string(R"({"jsonrpc":"2.0","id":7,"result":)") + item.result + "}"));
		const std::string written = log.Text();
		UAM_ASSERT(uam::strings::Contains(written, std::string("method=") + item.method + " request_id=7 detail=\"result=bytes=" + std::to_string(nlohmann::json::parse(item.result).dump().size()) + " " + item.shown + "\""));
		UAM_ASSERT(!uam::strings::Contains(written, "private"));
	}
}

UAM_TEST(DiagnosticLogCountsAnswersAndHidesSecretOnes)
{
	uam::secrets::ResetForTests();
	struct Forget { ~Forget() { uam::secrets::ResetForTests(); } } forget;
	CapturedLog log;
	uam::AppState app;
	app.data_root = log.temp.root / "data";
	ChatSession chat;
	chat.id = "chat-answers";
	chat.provider_id = "codex-cli";
	app.chats.push_back(chat);
	auto owned = std::make_unique<uam::AcpSessionState>();
	uam::AcpSessionState& session = *owned;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "codex-app-server";
	InjectedAcpInput input;
	input.Attach(session);
	session.processing = session.waiting_for_user_input = true;
	session.pending_user_input.request_id_json = "7";
	uam::AcpUserInputQuestionState name;
	name.id = "What is your name?";
	uam::AcpUserInputQuestionState key;
	key.id = "key";
	key.is_secret = true;
	uam::AcpUserInputQuestionState region = key;
	region.id = "region";
	region.options = {{"Production", ""}};
	session.pending_user_input.questions = {name, key, region};
	app.acp_sessions.push_back(std::move(owned));
	std::string error;
	UAM_ASSERT(uam::ResolveAcpUserInput(app, chat.id, "7", {{name.id, {"Private Person"}}, {"key", {"hunter2-typed"}}, {"region", {"Production"}}}, &error));
	const std::string written = log.Text();
	UAM_ASSERT(uam::strings::Contains(written, "event=write reason=sent"));
	UAM_ASSERT(uam::strings::Contains(written, "response_result=bytes="));
	UAM_ASSERT(uam::strings::Contains(written, " answers=3\""));
	for (const char* typed : {"Private Person", "What is your name", "hunter2"}) UAM_ASSERT(!uam::strings::Contains(written, typed));
	// A diagnostic field is cut before the line is written, so a value across that cut must already be hidden.
	uam::acp_detail::AppendAcpDiagnostic(session, "provider", "note", "", "", false, 0, std::string(505, '.') + "hunter2-typed", "");
	UAM_ASSERT(!uam::strings::Contains(log.Text(), "hunter2"));
	// A provider that repeats the secret answer later is covered too; an offered option stays ordinary text.
	UAM_ASSERT_EQ(uam::secrets::Scrub("echo hunter2-typed to Production"), std::string("echo [redacted secret] to Production"));
	// The provider still receives the answers as typed.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!uam::strings::Contains(input.Bytes(), "\n") && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
	UAM_ASSERT(uam::strings::Contains(input.Bytes(), "hunter2-typed") && uam::strings::Contains(input.Bytes(), "Private Person"));
}

UAM_TEST(DiagnosticLogKeepsReviewOutcomesWithoutTheReviewersText)
{
	CapturedLog log;
	uam::AcpSessionState session;
	session.chat_id = "chat-review";
	uam::acp_detail::AppendAcpDiagnostic(session, "permission_review", "denied", "", "9", false, 0, "The command deletes private-folder.",
	    R"({"source":"model_output","modelReviewCompleted":true,"reviewerProviderId":"claude-cli","requestedModelId":"haiku"})");
	const std::string written = log.Text();
	UAM_ASSERT(uam::strings::Contains(written, "event=permission_review reason=denied"));
	UAM_ASSERT(uam::strings::Contains(written, "message=\"35 bytes\""));
	UAM_ASSERT(uam::strings::Contains(written, "modelReviewCompleted=true requestedModelId=haiku reviewerProviderId=claude-cli source=model_output"));
	UAM_ASSERT(!uam::strings::Contains(written, "private-folder"));
	UAM_ASSERT_EQ(session.diagnostics.back().message, std::string("The command deletes private-folder."));
}
