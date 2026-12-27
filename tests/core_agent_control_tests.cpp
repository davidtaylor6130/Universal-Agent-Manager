#include "common/companion/protocol.h"
#include "common/provider/copilot_native_history.h"
#include "core/chat_import_utils.h"
#include "cef/uam_bridge_request.h"
#include "common/platform/platform_speech_output.h"
#include "test_harness.h"
#include "durable_prompt_dispatch.h"
#include "common/platform/file_explorer_application.h"
#include "common/platform/powershell_selection.h"
#include "remote/remote_workspace_terminal.h"
#include "common/config/custom_icon.h"
#include "common/config/companion_network.h"
#include "app/chat_lifecycle_service.h"
#include "app/chat_search_service.h"
#include "app/local_chat_bundle_service.h"
#include "app/persistence_coordinator.h"
#include "app/transcript_retention_service.h"
#include "app/startup_native_import_service.h"
#include "app/runtime_orchestration_internal.h"
#include "app/managed_subagent_control_service.h"
#include "app/uam_control_service.h"
#include "cef/state_serializer.h"
#include "cef/uam_cef_client.h"
#include "cef/uam_query_handler_internal.h"
#include "cef/uam_query_handler_async.h"
#include "common/config/mcp_server_config.h"
#include "common/chat/chat_repository.h"
#include "common/chat/html_view.h"
#include "common/chat/html_view_render_check.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/acp_goal_loop.h"
#include "common/utils/diagnostic_log.h"
#include "common/usage/account_allowance_service.h"
#include "common/utils/time_utils.h"
#include "common/utils/uuid.h"

#include <cstdio>
#include <fstream>
#include <future>
#include <type_traits>

#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#include <versionhelpers.h>
#endif

#if defined(__APPLE__)
#include "common/platform/platform_application_macos.h"
#endif

using namespace uam_test;


UAM_TEST(AcpDiagnosticCapsPreserveUtf8AtEveryBoundary)
{
	const std::string text = std::string("A") + "\xC3\xA9" + "B" + "\xE2\x82\xAC" + "C" + "\xF0\x9F\x98\x80" + "D";
	for (std::size_t limit = 0; limit <= text.size(); ++limit)
	{
		const std::string capped = uam::acp_detail::CapDiagnosticString(text, limit);
		const std::string encoded = nlohmann::json{{"diagnostic", capped}}.dump();
		UAM_ASSERT_EQ(nlohmann::json::parse(encoded)["diagnostic"].get<std::string>(), capped);
		if (limit == text.size()) UAM_ASSERT_EQ(capped, text);
	}
}

namespace
{
/// <summary>Captures native requests using a private descriptor, including assertion cleanup.</summary>
class ManualCompactionWriter
{
public:
	explicit ManualCompactionWriter(uam::AcpSessionState& session) : m_session(session), m_file(std::tmpfile())
	{
		UAM_ASSERT(m_file != nullptr);
#if defined(_WIN32)
		m_session.stdin_write = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(m_file)));
		UAM_ASSERT(m_session.stdin_write != INVALID_HANDLE_VALUE && m_session.stdin_write != nullptr);
#else
		m_session.stdin_write_fd = fileno(m_file);
		UAM_ASSERT(m_session.stdin_write_fd >= 0);
#endif
		m_session.stdin_writer = std::make_shared<uam::platform::AsyncByteWriter>(
		    [this](const char* bytes, std::size_t count, std::string&) -> std::ptrdiff_t
		    { captured.append(bytes, count); return static_cast<std::ptrdiff_t>(count); }, [] {});
	}
	~ManualCompactionWriter()
	{
		Detach();
		std::fclose(m_file);
	}
	void Detach()
	{
		m_session.stdin_writer.reset();
#if defined(_WIN32)
		m_session.stdin_write = INVALID_HANDLE_VALUE;
#else
		m_session.stdin_write_fd = -1;
#endif
	}
	std::string captured;
private:
	uam::AcpSessionState& m_session;
	std::FILE* m_file;
};
}

UAM_TEST(PermissionReviewQueueAdvanceKeepsNewWorkerOwned)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_GEMINI_CLI
	TempDir temp("uam-review-queue-ownership");
	const fs::path shim = temp.root / "gemini";
	const fs::path marker = temp.root / "private-review-marker";
	UAM_ASSERT(uam::io::WriteTextFile(shim,
	    "#!/bin/sh\nprintf 'private-stub\\n' > \"$UAM_TEST_REVIEW_VECTOR_MARKER\"\n"
	    "printf '%s\\n' '{\"response\":\"{\\\"decision\\\":\\\"uncertain\\\",\\\"reason\\\":\\\"Controlled fixture.\\\"}\"}'\n"));
	fs::permissions(shim, fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write);
	ScopedEnvVar path("PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or(""));
	ScopedEnvVar reviewer_marker("UAM_TEST_REVIEW_VECTOR_MARKER", marker.string());
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = {ProviderProfileStore::DefaultGeminiProfile()};
	app.settings.permission_reviewer_provider_id = "gemini-cli";
	app.settings.permission_reviewer_model_id = "private-fake-model";
	ChatSession chat;
	chat.id = "review-vector";
	chat.provider_id = "gemini-cli";
	chat.command_safety_tier = "aiReview";
	chat.approval_mode = "manual";
	app.chats.push_back(chat);
	std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
	owned->chat_id = chat.id;
	owned->provider_id = chat.provider_id;
	owned->running = true;
	owned->processing = true;
	owned->waiting_for_permission = true;
	owned->current_mode_id = "default";
	owned->pending_permission.request_id_json = "7";
	owned->pending_permission.options = {{"allow-once", "Allow once", "allow_once"}};
	uam::AcpPendingPermissionState next;
	next.request_id_json = "8";
	next.title = "Inspect the private fixture";
	next.kind = "read";
	next.content = "Read the controlled fixture only.";
	next.provider_input_json = "{}";
	next.options = {{"allow-once", "Allow once", "allow_once"}};
	owned->queued_permissions.push_back(next);
	uam::AcpSessionState& session = *owned;
	app.acp_sessions.push_back(std::move(owned));
	ManualCompactionWriter transport(session);
	struct Cleanup
	{
		uam::AppState& app;
		~Cleanup() { uam::acp_detail::StopPermissionReviewTasks(app); }
	} cleanup{app};
	uam::AsyncPermissionReviewTask completed;
	completed.permission_review_incarnation = session.permission_review_incarnation;
	completed.chat_id = chat.id;
	completed.request_id_json = "7";
	completed.state = std::make_shared<AsyncProcessTaskState>();
	completed.state->result.ok = true;
	completed.state->result.output = R"({"decision":"approve","reason":"Controlled fixture only."})";
	completed.state->completed = true;
	app.permission_review_tasks.reserve(1);
	app.permission_review_tasks.push_back(std::move(completed));
	UAM_ASSERT_EQ(app.permission_review_tasks.capacity(), std::size_t{1});
	UAM_ASSERT(uam::acp_detail::PollPermissionReviewTasks(app));
	UAM_ASSERT_EQ(session.pending_permission.request_id_json, std::string("8"));
	UAM_ASSERT_EQ(app.permission_review_tasks.size(), std::size_t{1});
	UAM_ASSERT_EQ(app.permission_review_tasks.front().request_id_json, std::string("8"));
	UAM_ASSERT(app.permission_review_tasks.front().worker != nullptr);
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (!app.permission_review_tasks.front().state->completed.load() && std::chrono::steady_clock::now() < deadline)
		std::this_thread::yield();
	UAM_ASSERT(app.permission_review_tasks.front().state->completed.load());
	UAM_ASSERT(fs::exists(marker));
	UAM_ASSERT(session.stdin_writer->Flush(std::chrono::seconds(1)));
	UAM_ASSERT(transport.captured.find("\"id\":7") != std::string::npos);
	UAM_ASSERT(transport.captured.find("\"id\":8") == std::string::npos);
#endif
}

UAM_TEST(OpenCodePermissionFeedbackDoesNotWaitForInteractionTimestampStorage)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_GEMINI_CLI && UAM_ENABLE_RUNTIME_OPENCODE_CLI
	TempDir temp("uam-opencode-permission-feedback");
	const fs::path shim = temp.root / "gemini";
	UAM_ASSERT(uam::io::WriteTextFile(shim,
	    "#!/bin/sh\nprintf '%s\\n' '" +
	    nlohmann::json{{"decision", "uncertain"}, {"reason", "Private fixture."}}.dump() + "'\n"));
	fs::permissions(shim, fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write);
	ScopedEnvVar path("PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or(""));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = {ProviderProfileStore::DefaultGeminiProfile()};
	app.settings.permission_reviewer_provider_id = "gemini-cli";
	app.settings.permission_reviewer_model_id = "private-fake-model";
	ChatSession chat;
	chat.id = "opencode-permission-feedback";
	chat.provider_id = "opencode-cli";
	chat.workspace_directory = temp.root.string();
	chat.command_safety_tier = "aiReview";
	app.chats.push_back(chat);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
	owned->chat_id = chat.id;
	owned->provider_id = chat.provider_id;
	owned->protocol_kind = "opencode-acp";
	owned->running = owned->processing = owned->session_ready = true;
	owned->current_mode_id = "default";
	uam::AcpSessionState& session = *owned;
	app.acp_sessions.push_back(std::move(owned));
	ManualCompactionWriter transport(session);
	struct Cleanup
	{
		uam::AppState& app;
		~Cleanup() { uam::acp_detail::StopPermissionReviewTasks(app); }
	} cleanup{app};
	const std::shared_ptr<PreparedChatSave> prepared = ChatRepository::PrepareChatSave(app.data_root, app.chats.front());
	UAM_ASSERT(prepared != nullptr);
	std::promise<void> entered;
	std::future<void> locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	const bool handled = uam::ProcessAcpLineForTests(app, session, app.chats.front(), R"({"jsonrpc":"2.0","id":51,"method":"session/request_permission","params":{"toolCall":{"toolCallId":"private-read","title":"Read controlled fixture","kind":"read","status":"pending","rawInput":{"filePath":"private-fixture.txt"}},"options":[{"optionId":"once","name":"Allow once","kind":"allow_once"},{"optionId":"reject","name":"Reject","kind":"reject_once"}]}})");
	const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(handled);
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(250));
	UAM_ASSERT(session.waiting_for_permission);
	UAM_ASSERT_EQ(session.pending_permission.request_id_json, std::string("51"));
	UAM_ASSERT_EQ(app.permission_review_tasks.size(), std::size_t{1});
	UAM_ASSERT(app.permission_review_tasks.front().worker != nullptr);
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!app.pending_chat_save_at_by_chat_id.empty() && std::chrono::steady_clock::now() < deadline)
	{
		uam::FlushPendingChatSaves(app);
		std::this_thread::yield();
	}
	UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT(!session.interaction_at.empty());
	UAM_ASSERT_EQ(saved->interaction_at, session.interaction_at);
	UAM_ASSERT(session.stdin_writer->Flush(std::chrono::seconds(1)));
	UAM_ASSERT(transport.captured.empty());
#endif
}

UAM_TEST(OpenCodePermissionReviewUsesIsolatedVerdictsAndPersistsOwnedResults)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_GEMINI_CLI && UAM_ENABLE_RUNTIME_OPENCODE_CLI
	for (const std::string scenario : {"approve", "deny", "uncertain", "malformed", "doom", "sensitive"})
	{
		TempDir temp("uam-opencode-review-result");
		const fs::path shim = temp.root / "gemini";
		const fs::path marker = temp.root / "reviewer-ran";
		const std::string verdict = scenario == "malformed" ? "invalid fixture result" :
		    nlohmann::json{{"decision", scenario}, {"reason", "Private fixture verdict."}}.dump();
		UAM_ASSERT(uam::io::WriteTextFile(shim,
		    "#!/bin/sh\nprintf 'private-fixture\\n' > \"$UAM_TEST_OPENCODE_REVIEW_MARKER\"\nprintf '%s\\n' '" +
		    verdict + "'\n"));
		fs::permissions(shim, fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write);
		ScopedEnvVar path("PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or(""));
		ScopedEnvVar review_marker("UAM_TEST_OPENCODE_REVIEW_MARKER", marker.string());
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.provider_profiles = {ProviderProfileStore::DefaultGeminiProfile()};
		app.settings.permission_reviewer_provider_id = "gemini-cli";
		app.settings.permission_reviewer_model_id = "private-fake-model";
		ChatSession chat;
		chat.id = "opencode-review-result";
		chat.provider_id = "opencode-cli";
		chat.workspace_directory = temp.root.string();
		chat.command_safety_tier = "aiReview";
		app.chats.push_back(chat);
		std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
		owned->chat_id = chat.id;
		owned->provider_id = chat.provider_id;
		owned->protocol_kind = "opencode-acp";
		owned->running = owned->processing = owned->session_ready = true;
		owned->current_mode_id = "default";
		uam::AcpSessionState& session = *owned;
		app.acp_sessions.push_back(std::move(owned));
		ManualCompactionWriter transport(session);
		struct Cleanup
		{
			uam::AppState& app;
			~Cleanup() { uam::acp_detail::StopPermissionReviewTasks(app); }
		} cleanup{app};
		nlohmann::json frame = {{"jsonrpc", "2.0"}, {"id", 88}, {"method", "session/request_permission"},
		    {"params", {{"toolCall", {{"toolCallId", "reviewed-tool"}, {"title", scenario == "doom" ? "doom_loop" : "Read controlled fixture"},
		    {"kind", "read"}, {"status", "pending"}, {"rawInput", scenario == "sensitive" ?
		    nlohmann::json{{"password", "fixture-private"}} : nlohmann::json{{"filePath", "private-fixture.txt"}}}}},
		    {"options", nlohmann::json::array({{{"optionId", "once"}, {"name", "Allow once"}, {"kind", "allow_once"}},
		    {{"optionId", "always"}, {"name", "Allow always"}, {"kind", "allow_always"}},
		    {{"optionId", "reject"}, {"name", "Reject"}, {"kind", "reject_once"}}})}}}};
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
		UAM_ASSERT(session.waiting_for_permission);
		if (scenario == "doom" || scenario == "sensitive")
		{
			UAM_ASSERT(app.permission_review_tasks.empty());
			UAM_ASSERT(!fs::exists(marker));
			UAM_ASSERT(session.stdin_writer->Flush(std::chrono::seconds(1)));
			UAM_ASSERT(transport.captured.empty());
			continue;
		}
		UAM_ASSERT_EQ(app.permission_review_tasks.size(), std::size_t{1});
		// Complete the first wait snapshot before consuming the independent review result.
		(void)uam::acp_detail::SyncAcpToolCallsToAssistantMessage(app.chats.front(), session, true);
		UAM_ASSERT(uam::acp_detail::SaveChatQuietly(app, app.chats.front()));
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!app.permission_review_tasks.front().state->completed.load() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::yield();
		UAM_ASSERT(app.permission_review_tasks.front().state->completed.load());
		UAM_ASSERT(fs::exists(marker));
		UAM_ASSERT(uam::acp_detail::PollPermissionReviewTasks(app));
		UAM_ASSERT(app.permission_review_tasks.empty());
		const std::chrono::steady_clock::time_point save_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!app.pending_chat_save_at_by_chat_id.empty() && std::chrono::steady_clock::now() < save_deadline)
		{
			uam::FlushPendingChatSaves(app);
			std::this_thread::yield();
		}
		UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
		UAM_ASSERT(session.stdin_writer->Flush(std::chrono::seconds(1)));
		const bool decided = scenario == "approve" || scenario == "deny";
		UAM_ASSERT_EQ(session.waiting_for_permission, !decided);
		if (decided)
		{
			const nlohmann::json response = nlohmann::json::parse(transport.captured);
			UAM_ASSERT_EQ(response["id"].get<int>(), 88);
			UAM_ASSERT_EQ(response["result"]["outcome"]["optionId"].get<std::string>(), scenario == "approve" ? std::string("once") : std::string("reject"));
		}
		else UAM_ASSERT(transport.captured.empty());
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(saved.has_value());
		bool persisted = false;
		for (const Message& message : saved->messages)
			for (const ToolCall& tool : message.tool_calls)
				if (tool.id == "reviewed-tool")
					persisted = uam::strings::Contains(tool.result_text, "AI Review (" + (scenario == "malformed" ? std::string("error") : scenario) + "):");
		UAM_ASSERT(persisted);
	}
#endif
}

UAM_TEST(ManualCompactionSendsNativeRequestAndPreservesConversationAndGoal)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-manual-compact");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "compact";
	chat.provider_id = "codex-cli";
	Message message;
	message.content = "Existing conversation";
	chat.messages.push_back(message);
	Message assistant;
	assistant.role = MessageRole::Assistant;
	assistant.content = "Completed answer";
	assistant.processing_time_ms = 1234;
	assistant.stop_reason = "completed";
	chat.messages.push_back(assistant);
	Goal goal;
	goal.id = "goal";
	goal.objective = "Keep working";
	goal.loop_count = 7;
	chat.goals.push_back(goal);
	chat.active_goal_id = goal.id;
	app.chats.push_back(chat);
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = uam::provider_profile_constants::kProtocolCodexAppServer;
	session.codex_thread_id = "thread-compact";
	session.running = true;
	session.session_ready = true;
	session.turn_user_message_index = 0;
	session.turn_first_user_message_index = 0;
	session.current_assistant_message_index = 1;
	session.turn_assistant_message_index = 1;
	session.turn_checkpoint_eligible = true;
	session.turn_started_time_s = uam::GetAppTimeSeconds() - 5.0;
	const double previous_start = session.turn_started_time_s;
	ManualCompactionWriter transport(session);
	std::string error;
	UAM_ASSERT(uam::CompactAcpSession(app, chat.id, &error));
	UAM_ASSERT_EQ(session.turn_user_message_index, -1);
	UAM_ASSERT_EQ(session.turn_first_user_message_index, -1);
	UAM_ASSERT_EQ(session.current_assistant_message_index, -1);
	UAM_ASSERT_EQ(session.turn_assistant_message_index, -1);
	UAM_ASSERT(!session.turn_checkpoint_eligible);
	UAM_ASSERT(session.turn_started_time_s > previous_start);
	UAM_ASSERT(session.stdin_writer->Flush(std::chrono::seconds(1)));
	const nlohmann::json request = nlohmann::json::parse(transport.captured);
	UAM_ASSERT_EQ(request["method"].get<std::string>(), std::string("thread/compact/start"));
	UAM_ASSERT_EQ(request["params"]["threadId"].get<std::string>(), session.codex_thread_id);
	const int request_id = request["id"].get<int>();
	UAM_ASSERT(session.manual_compaction_pending && session.processing);
	UAM_ASSERT(!uam::CompactAcpSession(app, chat.id, &error));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"id", request_id}, {"result", nlohmann::json::object()}}.dump()));
	UAM_ASSERT(session.manual_compaction_pending && session.processing);
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"method", "turn/completed"}, {"params", {{"threadId", session.codex_thread_id}, {"turn", {{"id", "previous-turn"}, {"status", "completed"}}}}}}.dump()));
	UAM_ASSERT(session.manual_compaction_pending && session.processing);
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"method", "turn/started"}, {"params", {{"threadId", session.codex_thread_id}, {"turn", {{"id", "compact-turn"}}}}}}.dump()));
	UAM_ASSERT(!uam::SteerAcpPrompt(app, chat.id, "Follow up", {}, {}, false, &error));
	UAM_ASSERT(error.find("compaction") != std::string::npos);
	UAM_ASSERT(transport.captured.find("turn/steer") == std::string::npos);
	UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{2});
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"method", "turn/completed"}, {"params", {{"threadId", session.codex_thread_id}, {"turn", {{"id", "stale-turn"}, {"status", "completed"}}}}}}.dump()));
	UAM_ASSERT(session.manual_compaction_pending);
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"method", "turn/completed"}, {"params", {{"threadId", session.codex_thread_id}, {"turn", {{"id", "compact-turn"}, {"status", "completed"}}}}}}.dump()));
	UAM_ASSERT(!session.manual_compaction_pending && !session.processing);
	UAM_ASSERT(session.pending_request_methods.empty());
	UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{2});
	UAM_ASSERT_EQ(app.chats.front().messages.front().content, message.content);
	UAM_ASSERT_EQ(app.chats.front().messages.back().content, assistant.content);
	UAM_ASSERT_EQ(app.chats.front().messages.back().processing_time_ms, assistant.processing_time_ms);
	UAM_ASSERT_EQ(app.chats.front().messages.back().stop_reason, assistant.stop_reason);
	UAM_ASSERT(!app.chats.front().messages.back().interrupted);
	UAM_ASSERT_EQ(app.chats.front().goals.front().loop_count, 7);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	// Completion can arrive before the empty RPC acknowledgement.
	session.manual_compaction_pending = true;
	session.processing = true;
	session.codex_turn_id = "second-compact-turn";
	session.inactivity_timeout_pending = true;
	session.cancel_requested = true;
	session.cancel_requested_time_s = uam::GetAppTimeSeconds() - 10.0;
	session.pending_request_methods[73] = "thread/compact/start";
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"method", "turn/completed"}, {"params", {{"threadId", session.codex_thread_id}, {"turn", {{"id", "second-compact-turn"}, {"status", "completed"}}}}}}.dump()));
	UAM_ASSERT(session.pending_request_methods.empty());
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"id", 73}, {"result", nlohmann::json::object()}}.dump()));
	UAM_ASSERT(!session.processing && !session.manual_compaction_pending);
	UAM_ASSERT(!session.inactivity_timeout_pending && !session.cancel_requested);
	UAM_ASSERT_EQ(session.cancel_requested_time_s, 0.0);
	UAM_ASSERT_EQ(uam::AcpTurnInactivityRecovery(session, uam::GetAppTimeSeconds(), 1.0), uam::AcpTurnInactivityRecoveryAction::None);
	UAM_ASSERT_EQ(app.chats.front().goals.front().loop_count, 7);

#endif
}

UAM_TEST(ManualCompactionRejectsUnavailableBusyRemoteAndUnsupportedSessions)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "compact";
	app.chats.push_back(chat);
	std::string error;
	UAM_ASSERT(!uam::CompactAcpSession(app, chat.id, &error));
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	session.chat_id = chat.id;
	session.provider_id = "codex-cli";
	session.protocol_kind = uam::provider_profile_constants::kProtocolCodexAppServer;
	session.codex_thread_id = "thread";
	session.running = true;
	session.session_ready = true;
	for (int condition = 0; condition < 5; ++condition)
	{
		session.processing = condition == 0;
		session.cancel_requested = condition == 1;
		session.waiting_for_user_input = condition == 2;
		session.queued_user_prompts.clear();
		if (condition == 3) session.queued_user_prompts.emplace_back();
		session.pending_request_methods.clear();
		if (condition == 4) session.pending_request_methods[41] = "control";
		UAM_ASSERT(!uam::CompactAcpSession(app, chat.id, &error));
		UAM_ASSERT(!error.empty());
	}
	session.pending_request_methods.clear();
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	app.chats.front().execution_host_id = "remote";
	UAM_ASSERT(!uam::CompactAcpSession(app, chat.id, &error));
	UAM_ASSERT(error.find("up-to-date SSH helper") != std::string::npos);
	app.chats.front().execution_host_id = "local";
#endif
	session.provider_id = "gemini-cli";
	UAM_ASSERT(!uam::CompactAcpSession(app, chat.id, &error));
	UAM_ASSERT(error.find("can't compact") != std::string::npos);
	UAM_ASSERT(!session.manual_compaction_pending);
	UAM_ASSERT(app.chats.front().messages.empty());
}

UAM_TEST(ManualCompactionTransportAndRpcFailuresDoNotLeaveSessionBusy)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	uam::AppState app;
	ChatSession chat;
	chat.id = "compact";
	app.chats.push_back(chat);
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	session.chat_id = chat.id;
	session.provider_id = "codex-cli";
	session.protocol_kind = uam::provider_profile_constants::kProtocolCodexAppServer;
	session.codex_thread_id = "thread";
	session.running = true;
	session.session_ready = true;
	std::string error;
	UAM_ASSERT(!uam::CompactAcpSession(app, chat.id, &error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT(session.pending_request_methods.empty());
	UAM_ASSERT(!session.manual_compaction_pending && !session.processing);
	session.manual_compaction_pending = true;
	session.processing = true;
	session.pending_request_methods[42] = "thread/compact/start";
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"id", 42}, {"error", {{"code", -32601}, {"message", "Unsupported compaction"}}}}.dump()));
	UAM_ASSERT(!session.manual_compaction_pending && !session.processing);
	UAM_ASSERT(session.pending_request_methods.empty());
	UAM_ASSERT(session.last_error.find("Unsupported compaction") != std::string::npos);
	UAM_ASSERT(app.chats.front().messages.empty());
#endif
}

UAM_TEST(ManualCompactionCancellationAndFailurePreserveCompletedMessageMetadata)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	for (int settlement = 0; settlement < 4; ++settlement)
	{
		TempDir temp("uam-compact-settlement");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "compact";
		chat.provider_id = "codex-cli";
		Message message;
		message.role = MessageRole::Assistant;
		message.content = "Already completed";
		message.processing_time_ms = 4567;
		message.stop_reason = "completed";
		chat.messages.push_back(message);
		Goal goal;
		goal.id = "active-provider-goal";
		goal.objective = "Keep the provider goal active";
		goal.execution_owner = "provider";
		goal.provider_command = "/autopilot";
		chat.goals.push_back(goal);
		chat.active_goal_id = goal.id;
		app.chats.push_back(chat);
		app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
		uam::AcpSessionState& session = *app.acp_sessions.back();
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = uam::provider_profile_constants::kProtocolCodexAppServer;
		session.codex_thread_id = "thread";
		session.session_id = "thread";
		session.running = true;
		session.session_ready = true;
		session.current_assistant_message_index = 0;
		session.turn_assistant_message_index = 0;
		session.turn_started_time_s = uam::GetAppTimeSeconds() - 30.0;
		session.last_turn_outcome = "completed";
		ManualCompactionWriter transport(session);
		std::string error;
		UAM_ASSERT(uam::CompactAcpSession(app, chat.id, &error));
		UAM_ASSERT(session.stdin_writer->Flush(std::chrono::seconds(1)));
		const int request_id = nlohmann::json::parse(transport.captured)["id"].get<int>();
		if (settlement != 0)
		{
			session.codex_turn_id = "maintenance";
			if (settlement == 1)
				UAM_ASSERT(uam::CancelAcpTurn(app, chat.id, &error));
			else
			{
				app.settings.active_turn_inactivity_timeout_seconds = 1;
				session.turn_started_time_s = 1.0;
				session.last_runtime_activity_time_s = 1.0;
				UAM_ASSERT(uam::HandleAcpTurnInactivityTimeout(app, session, app.chats.front(), 600.0));
				UAM_ASSERT(session.inactivity_timeout_pending);
				UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
			}
			if (settlement == 3)
			{
				// Forced stop may close session descriptors; the fixture keeps its private FILE ownership.
				UAM_ASSERT(session.stdin_writer->Flush(std::chrono::seconds(1)));
				transport.Detach();
				session.cancel_requested_time_s = 1.0;
				UAM_ASSERT(uam::HandleAcpTurnInactivityTimeout(app, session, app.chats.front(), 600.0));
			}
			else
			{
				UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
				    nlohmann::json{{"method", "turn/completed"}, {"params", {{"threadId", session.codex_thread_id}, {"turn", {{"id", "maintenance"}, {"status", "interrupted"}}}}}}.dump()));
			}
		}
		else
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
			    nlohmann::json{{"id", request_id}, {"error", {{"code", -32601}, {"message", "Rejected compact"}}}}.dump()));
		}
		UAM_ASSERT(!session.manual_compaction_pending && !session.processing);
		UAM_ASSERT(!session.inactivity_timeout_pending);
		UAM_ASSERT_EQ(session.cancel_requested_time_s, 0.0);
		UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{1});
		UAM_ASSERT_EQ(app.chats.front().messages.front().content, message.content);
		UAM_ASSERT_EQ(app.chats.front().messages.front().processing_time_ms, message.processing_time_ms);
		UAM_ASSERT_EQ(app.chats.front().messages.front().stop_reason, message.stop_reason);
		UAM_ASSERT(!app.chats.front().messages.front().interrupted);
		UAM_ASSERT_EQ(session.last_turn_outcome, std::string("completed"));
		UAM_ASSERT(!session.goal_resume_suppressed);
		UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	}
#endif
}

UAM_TEST(ManualCompactionRejectionDrainsQueuedUserFollowup)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-compact-followup");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "compact";
	chat.provider_id = "codex-cli";
	chat.workspace_directory = temp.root.string();
	chat.memory_enabled = false; chat.memory_level = "off";
	app.chats.push_back(chat);
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.process_execution_host_id = uam::execution_hosts::kLocalHostId;
	session.protocol_kind = uam::provider_profile_constants::kProtocolCodexAppServer;
	session.codex_thread_id = "thread";
	session.session_id = "thread";
	session.initialized = true;
	session.running = true;
	session.session_ready = true;
	session.current_mode_id = "default";
	ManualCompactionWriter transport(session);
	std::string error;
	UAM_ASSERT(uam::CompactAcpSession(app, chat.id, &error));
	UAM_ASSERT(session.stdin_writer->Flush(std::chrono::seconds(1)));
	const int request_id = nlohmann::json::parse(transport.captured)["id"].get<int>();
	uam::AcpQueuedUserPromptState queued;
	queued.text = "Follow up after compaction";
	session.queued_user_prompts.push_back(queued);
	app.chats.front().acp_queued_prompts.push_back(queued);
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"id", request_id}, {"error", {{"code", -32601}, {"message", "Rejected compact"}}}}.dump()));
	AwaitDurablePromptDispatch(app, session, app.chats.front());
	UAM_ASSERT(session.stdin_writer->Flush(std::chrono::seconds(1)));
	UAM_ASSERT(!session.manual_compaction_pending);
	UAM_ASSERT(session.queued_user_prompts.empty());
	UAM_ASSERT(session.processing && session.prompt_request_id != 0);
	UAM_ASSERT(transport.captured.find("turn/start") != std::string::npos);
	UAM_ASSERT(transport.captured.find(queued.text) != std::string::npos);
	UAM_ASSERT_EQ(app.chats.front().messages.front().content, queued.text);
#endif
}

UAM_TEST(ManualCompactionStreamErrorWaitsForItsCompletionWithoutSettlingGoal)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-compact-stream-error");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "compact";
	chat.provider_id = "codex-cli";
	Goal goal;
	goal.id = "goal";
	goal.objective = "Keep working";
	goal.loop_count = 7;
	chat.goals.push_back(goal);
	chat.active_goal_id = goal.id;
	app.chats.push_back(chat);
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = uam::provider_profile_constants::kProtocolCodexAppServer;
	session.codex_thread_id = "thread";
	session.session_id = "thread";
	session.running = true;
	session.session_ready = true;
	ManualCompactionWriter transport(session);
	std::string error;
	UAM_ASSERT(uam::CompactAcpSession(app, chat.id, &error));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"method", "turn/started"}, {"params", {{"threadId", "thread"}, {"turn", {{"id", "maintenance"}}}}}}.dump()));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"method", "error"}, {"params", {{"threadId", "thread"}, {"turnId", "maintenance"}, {"error", {{"message", "Context compaction failed"}}}, {"willRetry", false}}}}.dump()));
	UAM_ASSERT(session.manual_compaction_pending && session.processing);
	UAM_ASSERT(session.last_error.find("Context compaction failed") != std::string::npos);
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(),
	    nlohmann::json{{"method", "turn/completed"}, {"params", {{"threadId", "thread"}, {"turn", {{"id", "maintenance"}, {"status", "failed"}, {"error", {{"message", "Context compaction failed"}}}}}}}}.dump()));
	UAM_ASSERT(!session.manual_compaction_pending && !session.processing);
	UAM_ASSERT(session.pending_request_methods.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().loop_count, 7);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT(app.chats.front().messages.empty());
#endif
}

UAM_TEST(CompanionLanRepairPreservesCredentialsAndRejectsCustomOrUnavailableAddresses)
{
	nlohmann::json config = {{"origin", "https://192.168.1.30:58950"}, {"token_file", "unchanged-token"}};
	nlohmann::json proxy = {
	    {"apps", {{"http", {{"listen", {"127.0.0.1:58950", "192.168.1.30:58950"}},
	                       {"host", {"192.168.1.30"}}, {"upstream", "127.0.0.1:58949"}}},
	              {"tls", {{"subjects", {"192.168.1.30"}}}}}},
	    {"storage", {{"root", "certificate-storage"}}}};
	const nlohmann::json original_config = config;
	const nlohmann::json original_proxy = proxy;
	for (const std::string& address : {"192.168.1.40", "8.8.8.8", "10.invalid", "172.32.1.1"})
	{
		UAM_ASSERT(!uam::companion::RepairLanAddress(config, proxy, address, {"192.168.1.20", "8.8.8.8", "10.invalid", "172.32.1.1"}));
		UAM_ASSERT(config == original_config);
		UAM_ASSERT(proxy == original_proxy);
	}
	nlohmann::json custom = original_config;
	custom["origin"] = "https://uam.example.com:58950";
	UAM_ASSERT(!uam::companion::RepairLanAddress(custom, proxy, "192.168.1.20", {"192.168.1.20"}));
	UAM_ASSERT(uam::companion::RepairLanAddress(config, proxy, "192.168.1.20", {"192.168.1.20"}));
	UAM_ASSERT_EQ(config["origin"].get<std::string>(), std::string("https://192.168.1.20:58950"));
	UAM_ASSERT(config["token_file"] == original_config["token_file"]);
	UAM_ASSERT(proxy["storage"] == original_proxy["storage"]);
	UAM_ASSERT_EQ(proxy["apps"]["http"]["listen"][1].get<std::string>(), std::string("192.168.1.20:58950"));
	UAM_ASSERT_EQ(proxy["apps"]["http"]["listen"][0].get<std::string>(), std::string("127.0.0.1:58950"));
	UAM_ASSERT_EQ(proxy["apps"]["http"]["upstream"].get<std::string>(), std::string("127.0.0.1:58949"));
	UAM_ASSERT_EQ(proxy["apps"]["tls"]["subjects"][0].get<std::string>(), std::string("192.168.1.20"));
}

UAM_TEST(BoundedJsonSerializationCountsEscapingAndFinalNewline)
{
	JsonValue root = uam::json::Object();
	uam::json::SetString(root, "escaped\"key", std::string("\0\n\t\\\"", 5));
	JsonValue items = uam::json::Array();
	uam::json::PushValue(items, uam::json::Number(1.25));
	uam::json::PushValue(items, uam::json::Bool(true));
	uam::json::PushValue(items, JsonValue{});
	uam::json::SetValue(root, "items", std::move(items));
	const std::string expected = SerializeJson(root);
	UAM_ASSERT_EQ(SerializeJson(root, expected.size()), expected);
	for (const std::size_t limit : {std::size_t{0}, expected.size() - 1})
	{
		bool rejected = false;
		try { (void)SerializeJson(root, limit); }
		catch (const std::length_error&) { rejected = true; }
		UAM_ASSERT(rejected);
	}
}

UAM_TEST(JsonSerializationPreservesMixedSpansAndExactByteLimit)
{
	const std::string plain(1024U * 1024U, 'x');
	std::string controls;
	for (int value = 0; value < 32; ++value) controls.push_back(static_cast<char>(value));
	const std::string input = "\"\\" + plain + controls + "é😀" + plain + "\\\"";
	const std::string escaped_controls =
	    "\\u0000\\u0001\\u0002\\u0003\\u0004\\u0005\\u0006\\u0007"
	    "\\b\\t\\n\\u000b\\f\\r\\u000e\\u000f"
	    "\\u0010\\u0011\\u0012\\u0013\\u0014\\u0015\\u0016\\u0017"
	    "\\u0018\\u0019\\u001a\\u001b\\u001c\\u001d\\u001e\\u001f";
	const std::string expected = "\"\\\"\\\\" + plain + escaped_controls + "é😀" + plain + "\\\\\\\"\"\n";
	const JsonValue value = uam::json::String(input);
	UAM_ASSERT_EQ(SerializeJson(value), expected);
	UAM_ASSERT_EQ(SerializeJson(value, expected.size()), expected);
	const std::optional<JsonValue> parsed = ParseJson(expected);
	UAM_ASSERT(parsed.has_value());
	UAM_ASSERT_EQ(parsed->string_value, input);
	for (const std::size_t limit : {std::size_t{0}, plain.size(), expected.size() - 1})
	{
		bool rejected = false;
		try { (void)SerializeJson(value, limit); }
		catch (const std::length_error&) { rejected = true; }
		UAM_ASSERT(rejected);
	}
	UAM_ASSERT_EQ(SerializeJson(uam::json::String(""), 3), std::string("\"\"\n"));
}

UAM_TEST(JsonParserPreservesLongSpansAndRejectsMalformedBoundaries)
{
	const std::string plain(1024U * 1024U, 'x');
	const std::string escaped = R"(\u0000\/\\\"\b\f\n\r\t\u00e9\uD83D\uDE00)";
	const std::string encoded = "\"" + plain + escaped + plain + "\"";
	const std::string decoded = plain + std::string("\0/\\\"\b\f\n\r\t", 9) + "é😀" + plain;
	const std::optional<JsonValue> value = ParseJson(encoded);
	UAM_ASSERT(value.has_value());
	UAM_ASSERT_EQ(value->string_value, decoded);
	const std::optional<JsonValue> object = ParseJson("{\"" + plain + "\":" + encoded + "}");
	UAM_ASSERT(object.has_value());
	UAM_ASSERT(object->Find(plain) != nullptr);
	UAM_ASSERT_EQ(object->Find(plain)->string_value, decoded);
	UAM_ASSERT(!ParseJson(encoded.substr(0, encoded.size() - 1)).has_value());
	UAM_ASSERT(!ParseJson(encoded + "trailing").has_value());
	for (int control = 0; control < 32; ++control)
		UAM_ASSERT(!ParseJson("\"" + plain + static_cast<char>(control) + "\"").has_value());
	for (const std::string suffix : {std::string("\\"), std::string("\\u"), std::string("\\u00"),
	     std::string("\\uD83D"), std::string("\\uD83D\\u"), std::string("\\q\""), std::string("\\uD83D\\u0000\"")})
		UAM_ASSERT(!ParseJson("\"" + plain + suffix).has_value());
}

UAM_TEST(OversizedChatSavePreservesExistingTranscript)
{
	TempDir temp("oversized-chat-save");
	const fs::path& root = temp.root;
	ChatSession chat;
	chat.id = "oversized-chat";
	chat.messages.push_back(Message{MessageRole::User, "Original transcript"});
	UAM_ASSERT(ChatRepository::SaveChat(root, chat));
	// Control bytes expand sixfold in JSON. Exercise the real save ceiling
	// without allocating a 256 MiB serialized document.
	chat.messages[0].content.assign(45U * 1024U * 1024U, '\0');
	UAM_ASSERT(!ChatRepository::SaveChat(root, chat));
	UAM_ASSERT(!ChatRepository::PrepareChatSave(root, chat));
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(root, chat.id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(saved->messages[0].content, std::string("Original transcript"));
}

UAM_TEST(AcpSteerKeepsExistingToolsInTheirOriginalMessage)
{
	using namespace uam::acp_detail;
	ChatSession chat;
	uam::AcpSessionState session;
	session.turn_serial = 7;
	session.turn_started_time_s = 12.0;
	session.tool_calls.push_back({.id = "old-tool", .title = "Read", .status = "in_progress"});
	AppendToolTurnEventIfNeeded(session, "old-tool");
	UAM_ASSERT(SyncAcpToolCallsToAssistantMessage(chat, session, true));
	UAM_ASSERT_EQ(chat.messages.size(), static_cast<std::size_t>(1));
	chat.messages.push_back(Message{MessageRole::User, "Focus on tests"});
	session.current_assistant_message_index = -1;
	session.turn_assistant_message_index = -1;
	session.turn_events.clear();
	session.pending_assistant_thoughts.clear();
	session.tool_calls.front().status = "completed";
	session.tool_calls.front().content = "Old result";
	AppendToolTurnEventIfNeeded(session, "old-tool");
	UAM_ASSERT(SyncAcpToolCallsToAssistantMessage(chat, session, true));
	UAM_ASSERT_EQ(chat.messages.size(), static_cast<std::size_t>(2));
	UAM_ASSERT(session.turn_events.empty());
	UAM_ASSERT_EQ(chat.messages.front().tool_calls.front().result_text, std::string("Old result"));
	UAM_ASSERT_EQ(chat.messages.front().blocks.front().tool_call_id, std::string("old-tool"));
	UAM_ASSERT(chat.messages.back().tool_calls.empty());
	session.tool_calls.push_back({.id = "new-tool", .title = "Test", .status = "in_progress"});
	AppendToolTurnEventIfNeeded(session, "new-tool");
	UAM_ASSERT(SyncAcpToolCallsToAssistantMessage(chat, session, true));
	UAM_ASSERT_EQ(AppendAssistantChunk(chat, session, "Testing now"), std::string("Testing now"));
	UAM_ASSERT_EQ(chat.messages.size(), static_cast<std::size_t>(3));
	UAM_ASSERT_EQ(chat.messages.back().tool_calls.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(chat.messages.back().tool_calls.front().id, std::string("new-tool"));
	UAM_ASSERT_EQ(session.tool_call_message_indices.at("old-tool"), 0);
	UAM_ASSERT_EQ(session.tool_call_message_indices.at("new-tool"), 2);
	session.tool_calls.front().content = "Updated old result";
	AppendToolTurnEventIfNeeded(session, "old-tool");
	UAM_ASSERT(SyncAcpToolCallsToAssistantMessage(chat, session, false));
	UAM_ASSERT_EQ(chat.messages.front().tool_calls.front().result_text, std::string("Updated old result"));
	UAM_ASSERT_EQ(chat.messages.front().blocks.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(chat.messages.back().tool_calls.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(chat.messages.back().blocks.front().tool_call_id, std::string("new-tool"));
	UAM_ASSERT(!HasTurnToolEvent(session, "old-tool"));
	UAM_ASSERT_EQ(session.turn_serial, 7);
	UAM_ASSERT_EQ(session.turn_started_time_s, 12.0);
	for (const int invalid_index : {-1, 1, 100})
	{
		session.tool_call_message_indices["old-tool"] = invalid_index;
		(void)SyncAcpToolCallsToAssistantMessage(chat, session, true);
		UAM_ASSERT(chat.messages[1].tool_calls.empty());
		UAM_ASSERT_EQ(chat.messages.back().tool_calls.size(), static_cast<std::size_t>(1));
	}
	ResetAcpTurnStreamState(session);
	UAM_ASSERT(session.tool_call_message_indices.empty());
}

UAM_TEST(DesktopDiagnosticsPersistRotateAndFallBackWithoutTouchingStdout)
{
	TempDir temp("uam-desktop-log");
	const fs::path log = temp.root / fs::path(u8"diagnostics-日志.log");
	fs::path previous = log;
	previous += ".1";
	std::ostringstream errors;
	std::ostringstream output;
	struct RestoreLogs
	{
		std::streambuf* error_buffer;
		std::streambuf* output_buffer;
		~RestoreLogs()
		{
			uam::diagnostics::StopFileLog();
			std::cerr.rdbuf(error_buffer);
			std::cout.rdbuf(output_buffer);
		}
	} restore{std::cerr.rdbuf(errors.rdbuf()), std::cout.rdbuf(output.rdbuf())};
	std::string error;
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error));
	uam::AppState app;
	uam::LogCliDiagnosticEvent(app, "test", "cli_failure", nullptr, "CLI diagnostic");
	uam::AcpSessionState session;
	uam::acp_detail::AppendAcpDiagnostic(session, "test", "acp_failure", "", "", false, 0, "ACP diagnostic", "");
	std::cout << "{\"id\":1}\n";
	uam::diagnostics::FlushFileLog();
	const std::string initial = uam::io::ReadTextFile(log);
	UAM_ASSERT(uam::strings::Contains(initial, "CLI diagnostic"));
	UAM_ASSERT(uam::strings::Contains(initial, "ACP diagnostic"));
	UAM_ASSERT(errors.str().empty());

	std::vector<std::jthread> writers;
	for (int worker = 0; worker < 4; ++worker)
	{
		writers.emplace_back([worker]
		{
			for (int entry = 0; entry < 25; ++entry)
				uam::diagnostics::Write("worker=" + std::to_string(worker) + ";entry=" + std::to_string(entry));
		});
	}
	writers.clear();
	uam::diagnostics::FlushFileLog();
	const std::string concurrent = uam::io::ReadTextFile(log);
	UAM_ASSERT_EQ(std::count(concurrent.begin(), concurrent.end(), '\n'), 102);
	for (int worker = 0; worker < 4; ++worker)
		for (int entry = 0; entry < 25; ++entry)
			UAM_ASSERT(uam::strings::Contains(concurrent, "worker=" + std::to_string(worker) + ";entry=" + std::to_string(entry) + "\n"));

	const std::string oversized(uam::diagnostics::kMaxEntryBytes * 2, 'x');
	for (std::size_t entry = 0; entry < 2 * uam::diagnostics::kMaxFileBytes / uam::diagnostics::kMaxEntryBytes + 2; ++entry)
	{
		uam::diagnostics::Write(oversized);
		if (entry % 16 == 0) uam::diagnostics::FlushFileLog();
	}
	uam::diagnostics::Write("latest-entry\nsecond-line");
	uam::diagnostics::StopFileLog();
	UAM_ASSERT(fs::file_size(log) <= uam::diagnostics::kMaxFileBytes);
	UAM_ASSERT(fs::file_size(previous) <= uam::diagnostics::kMaxFileBytes);
#if !defined(_WIN32)
	const fs::perms other_access = fs::perms::group_all | fs::perms::others_all;
	UAM_ASSERT((fs::status(log).permissions() & other_access) == fs::perms::none);
	UAM_ASSERT((fs::status(previous).permissions() & other_access) == fs::perms::none);
#endif
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(log), "latest-entry second-line"));
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(previous), "[truncated]"));
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error));
	uam::diagnostics::Write("after-reopen");
	uam::diagnostics::StopFileLog();
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(log), "latest-entry second-line"));

	UAM_ASSERT(uam::io::WriteTextFile(log, std::string(uam::diagnostics::kMaxFileBytes, 'x')));
	fs::remove(previous);
	fs::create_directory(previous);
	UAM_ASSERT(uam::io::WriteTextFile(previous / "keep", "keep"));
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error));
	uam::diagnostics::Write("fallback-entry");
	uam::diagnostics::FlushFileLog();
	UAM_ASSERT(uam::strings::Contains(errors.str(), "fallback-entry"));
	UAM_ASSERT_EQ(fs::file_size(log), uam::diagnostics::kMaxFileBytes);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(previous / "keep"), std::string("keep"));
	uam::diagnostics::StopFileLog();
	UAM_ASSERT(!uam::diagnostics::StartFileLog(temp.root / "missing" / "log", error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT(uam::io::WriteTextFile(log, std::string(uam::diagnostics::kMaxFileBytes + 1, 'x')));
	UAM_ASSERT(!uam::diagnostics::StartFileLog(log, error));
	UAM_ASSERT_EQ(fs::file_size(log), uam::diagnostics::kMaxFileBytes + 1);
	uam::diagnostics::Write("after-close");
	UAM_ASSERT(uam::strings::Contains(errors.str(), "after-close"));
	UAM_ASSERT_EQ(output.str(), std::string("{\"id\":1}\n"));
}

UAM_TEST(DesktopDiagnosticsRecoverOversizedLogsWithoutRemovingSpecialBackups)
{
	TempDir temp("uam-log-oversized");
	const fs::path log = temp.root / "uam.log";
	const fs::path previous = temp.root / "uam.log.1";
	const std::string oversized(uam::diagnostics::kMaxFileBytes + 1, 'x');
	UAM_ASSERT(uam::io::WriteTextFile(log, oversized));
	std::string error;
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error));
	uam::diagnostics::Write("logging recovered");
	uam::diagnostics::StopFileLog();
	UAM_ASSERT_EQ(uam::io::ReadTextFile(previous), oversized);
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(log), "logging recovered"));
	fs::remove(previous);
	fs::create_directory(previous);
	UAM_ASSERT(uam::io::WriteTextFile(log, oversized));
	UAM_ASSERT(!uam::diagnostics::StartFileLog(log, error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT(fs::is_directory(previous));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(log), oversized);
	fs::remove(previous);
#if !defined(_WIN32)
	const fs::path target = temp.root / "keep.log";
	UAM_ASSERT(uam::io::WriteTextFile(target, "keep"));
	fs::create_symlink(target, previous);
	UAM_ASSERT(!uam::diagnostics::StartFileLog(log, error));
	UAM_ASSERT(fs::is_symlink(fs::symlink_status(previous)));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(target), "keep");
	UAM_ASSERT_EQ(uam::io::ReadTextFile(log), oversized);
#endif
}

UAM_TEST(DesktopDiagnosticsRejectSpecialCurrentPathsWithoutOpeningThem)
{
	TempDir temp("uam-log-current-special");
	const fs::path log = temp.root / "uam.log";
	std::string error;
	fs::create_directory(log);
	UAM_ASSERT(!uam::diagnostics::StartFileLog(log, error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT(fs::is_directory(log));
	fs::remove(log);
#if !defined(_WIN32)
	const fs::path target = temp.root / "keep";
	UAM_ASSERT(uam::io::WriteTextFile(target, "keep"));
	const fs::perms permissions = fs::status(target).permissions();
	fs::create_symlink(target, log);
	UAM_ASSERT(!uam::diagnostics::StartFileLog(log, error));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(target), std::string("keep"));
	UAM_ASSERT_EQ(fs::status(target).permissions(), permissions);
	UAM_ASSERT(fs::is_symlink(fs::symlink_status(log)));
	fs::remove(log);
	fs::create_symlink(temp.root / "missing", log);
	UAM_ASSERT(!uam::diagnostics::StartFileLog(log, error));
	UAM_ASSERT(!fs::exists(temp.root / "missing"));
	fs::remove(log);
	UAM_ASSERT_EQ(::mkfifo(log.c_str(), 0600), 0);
	UAM_ASSERT(!uam::diagnostics::StartFileLog(log, error));
	UAM_ASSERT(fs::symlink_status(log).type() == fs::file_type::fifo);
	fs::remove(log);
#endif
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error));
	uam::diagnostics::Write("regular logging survives");
	uam::diagnostics::StopFileLog();
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(log), "regular logging survives"));
}

UAM_TEST(DesktopDiagnosticRetentionExpiresOnlyOldRegularBackupFiles)
{
	TempDir temp("uam-log-retention");
	const fs::path log = temp.root / "uam.log";
	const fs::path previous = temp.root / "uam.log.1";
	UAM_ASSERT(uam::io::WriteTextFile(previous, "old backup"));
	fs::last_write_time(previous, fs::file_time_type::clock::now() - std::chrono::hours(24 * 15));
	std::string error;
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error));
	uam::diagnostics::Write("current survives");
	uam::diagnostics::StopFileLog();
	UAM_ASSERT(!fs::exists(previous));
	UAM_ASSERT(uam::strings::Contains(uam::io::ReadTextFile(log), "current survives"));
	UAM_ASSERT(uam::io::WriteTextFile(previous, "recent backup"));
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error));
	uam::diagnostics::StopFileLog();
	UAM_ASSERT_EQ(uam::io::ReadTextFile(previous), "recent backup");
	fs::remove(previous);
	fs::create_directory(previous);
	UAM_ASSERT(uam::io::WriteTextFile(previous / "keep", "keep"));
	fs::last_write_time(previous, fs::file_time_type::clock::now() - std::chrono::hours(24 * 15));
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error));
	uam::diagnostics::StopFileLog();
	UAM_ASSERT_EQ(uam::io::ReadTextFile(previous / "keep"), "keep");
}


UAM_TEST(UamControlCapabilityBoundsGoalAuthorityReplayRateCancellationAndRestart)
{
	UAM_ASSERT(uam::UamControlService::SupportsStructuredProtocol("gemini-acp"));
	UAM_ASSERT(uam::UamControlService::SupportsStructuredProtocol("opencode-acp"));
	UAM_ASSERT(uam::UamControlService::SupportsStructuredProtocol("copilot-acp"));
	UAM_ASSERT(uam::UamControlService::SupportsStructuredProtocol("codex-app-server"));
	UAM_ASSERT(uam::UamControlService::SupportsStructuredProtocol("claude-code-stream-json"));
	TempDir temp("uam-control-capability");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", "gemini-cli");
	chat.uam_control_enabled = true;
	chat.uam_agent_id = "build";
	chat.command_safety_tier = "off";
	const std::string chat_id = chat.id;
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat_id;
	session->provider_id = "gemini-cli";
	session->running = true;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));

	auto issue = [&]() {
		nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
		UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(
		    app, *raw_session, app.chats.front(), "session/new", setup, &error));
		UAM_ASSERT_EQ(setup["params"]["mcpServers"].size(), static_cast<std::size_t>(1));
		const nlohmann::json& server = setup["params"]["mcpServers"][0];
		UAM_ASSERT_EQ(server.value("name", ""), std::string("uam-control"));
		UAM_ASSERT_EQ(server["args"].size(), static_cast<std::size_t>(1));
		UAM_ASSERT_EQ(server["args"][0].get<std::string>(), std::string("--uam-control-mcp"));
		// The capability directory and the session's request key travel only in the environment; a hidden-tool
		// list may follow (e.g. builds without Computer Use).
		UAM_ASSERT(server["env"].size() >= static_cast<std::size_t>(2) && server["env"].size() <= static_cast<std::size_t>(3));
		UAM_ASSERT_EQ(server["env"][1].value("name", ""), std::string("UAM_CONTROL_REQUEST_KEY"));
		for (const nlohmann::json& entry : server["env"])
			UAM_ASSERT(server["args"].dump().find(entry.value("value", "")) == std::string::npos);
		return raw_session->uam_control_capability_id;
	};
	auto call = [&](const std::string& capability, std::string request_id,
	                std::string method, nlohmann::json arguments = nlohmann::json::object(),
	                int64_t now = 1000000) {
		return uam::UamControlService::HandleRequestForTests(
		    app, capability,
		    {{"requestId", std::move(request_id)}, {"method", std::move(method)},
		     {"arguments", std::move(arguments)}}, now);
	};

	std::string capability = issue();
	app.chats.front().uam_control_enabled = false;
	const nlohmann::json disabled = call(capability, "disabled-control", "goal_get");
	UAM_ASSERT(!disabled.value("ok", true));
	UAM_ASSERT(disabled.value("error", "").find("disabled") != std::string::npos);
	app.chats.front().uam_control_enabled = true;
	UAM_ASSERT(!uam::UamControlService::HandleRequestForTests(
	    app, capability, {{"requestId", 1}, {"method", "goal_get"}, {"arguments", nlohmann::json::object()}},
	    1000000).value("ok", true));
	UAM_ASSERT(!uam::UamControlService::HandleRequestForTests(
	    app, capability, {{"requestId", "wrong-method-type"}, {"method", 1}, {"arguments", nlohmann::json::object()}},
	    1000000).value("ok", true));
	UAM_ASSERT(!call(capability, "wrong-objective-type", "goal_create",
	                 {{"objective", 1}, {"idempotencyKey", "wrong-type"}}).value("ok", true));
	const std::vector<std::pair<std::string, nlohmann::json>> strict_arguments = {
	    {"skill_list", {{"unexpected", "value"}}},
	    {"skill_read", {{"id", "skill"}, {"unexpected", "value"}}},
	    {"agent_list", {{"unexpected", "value"}}},
	    {"agent_status", {{"runId", "run"}, {"unexpected", "value"}}},
	    {"agent_delegate", {{"agentId", "agent"}, {"task", "task"}, {"maxDepth", "999"}}},
	    {"agent_cancel", {{"runId", "run"}, {"unexpected", "value"}}},
	    {"goal_get", {{"unexpected", "value"}}},
	    {"usage_report", {{"chatId", "another-chat"}}},
	    {"worktree_status", {{"path", "/"}}},
	    {"memory_search", {{"query", "widget"}, {"chatId", "another-chat"}}},
	    {"goal_create", {{"objective", "goal"}, {"idempotencyKey", "strict"}, {"maxTurns", "999"}}},
	};
	for (std::size_t index = 0; index < strict_arguments.size(); ++index)
	{
		UAM_ASSERT(!call(capability, "strict-" + std::to_string(index), strict_arguments[index].first,
		                 strict_arguments[index].second).value("ok", true));
	}
	UAM_ASSERT(uam::GoalService::FindActiveGoal(app, chat_id) == nullptr);
	UAM_ASSERT(!uam::UamControlService::ValidStdioToolCallForTests(
	    {{"method", 1}, {"params", {{"name", "goal_get"}, {"arguments", nlohmann::json::object()}}}}));
	UAM_ASSERT(!uam::UamControlService::ValidStdioToolCallForTests(
	    {{"method", "tools/call"}, {"params", {{"name", 1}, {"arguments", nlohmann::json::object()}}}}));
	UAM_ASSERT(!uam::UamControlService::ValidStdioToolCallForTests(
	    {{"method", "tools/call"}, {"params", {{"name", "goal_get"}, {"arguments", 1}}}}));
	UAM_ASSERT(uam::UamControlService::ValidStdioToolCallForTests(
	    {{"method", "tools/call"},
	     {"params", {{"name", "goal_get"}, {"arguments", nlohmann::json::object()}}}}));
	const nlohmann::json control_tools = uam::UamControlService::ToolDefinitionsForTests();
	const auto goal_tool = std::ranges::find(control_tools, "goal_create", [](const nlohmann::json& tool) {
		return tool.value("name", "");
	});
	const auto computer_use_tool = std::ranges::find(control_tools, "computer_use_request", [](const nlohmann::json& tool) {
		return tool.value("name", "");
	});
	UAM_ASSERT(goal_tool != control_tools.end());
	UAM_ASSERT(computer_use_tool != control_tools.end());
	UAM_ASSERT((*goal_tool)["inputSchema"]["required"] == nlohmann::json::array({"objective", "idempotencyKey"}));
	UAM_ASSERT((*computer_use_tool)["inputSchema"]["required"] == nlohmann::json::array({"reason"}));
	// Plan children rely on the standard read-only hint; anything that edits or widens access must not carry it.
	std::size_t hinted = 0;
	for (const auto& tool : control_tools)
	{
		const std::string name = tool.value("name", "");
		const bool read_only = name == "agent_list" || name == "agent_status" || name == "agent_wait" || name == "skill_list" ||
		    name == "skill_read" || name == "goal_get" || name == "user_question" || name == "notify" || name == "usage_report" ||
		    name == "worktree_status" || name == "memory_search" || name == "html_view_preview" || name == "html_view_publish" ||
		    name == "svn_publish_preview";
		UAM_ASSERT_EQ(tool.contains("annotations") && tool["annotations"].value("readOnlyHint", false), read_only);
		hinted += read_only ? 1 : 0;
	}
	UAM_ASSERT_EQ(hinted, std::size_t{14});
	const nlohmann::json read_only_goal = call(capability, "policy-read", "goal_get");
	UAM_ASSERT(read_only_goal.value("ok", false));
	UAM_ASSERT(!read_only_goal["result"].value("mutationToolsEnabled", true));
	UAM_ASSERT_EQ(read_only_goal["result"].value("mutationPolicy", ""), std::string("readOnly"));
	for (const std::string tier : {"off", "acceptEdits", "aiReview"})
	{
		app.chats.front().command_safety_tier = tier;
		const nlohmann::json pending = call(
		    capability, "policy-" + tier, "goal_create",
		    {{"objective", "Must remain unchanged."}, {"idempotencyKey", "policy-" + tier}},
		    uam::time::SystemEpochMillisecondsNow());
		UAM_ASSERT(pending.value("pendingApproval", false));
		const std::optional<uam::AcpPendingUserInputState> policy_question =
		    uam::UamControlService::PendingApprovalForChat(app, chat_id);
		UAM_ASSERT(policy_question.has_value());
		UAM_ASSERT_EQ(policy_question->questions.front().id, std::string("goalCreate"));
		UAM_ASSERT(uam::UamControlService::ResolveApproval(
		    app, chat_id, policy_question->request_id_json,
		    {{"goalCreate", {"Deny"}}}, &error));
		UAM_ASSERT(uam::GoalService::FindActiveGoal(app, chat_id) == nullptr);
	}
	app.chats.front().command_safety_tier = "yolo";
	app.chats.front().approval_mode = "plan";
	const nlohmann::json plan_rejected = call(
	    capability, "policy-plan", "goal_create",
	    {{"objective", "Plan must remain read-only."}, {"idempotencyKey", "policy-plan"}});
	UAM_ASSERT(!plan_rejected.value("ok", true));
	UAM_ASSERT(uam::GoalService::FindActiveGoal(app, chat_id) == nullptr);
	app.chats.front().approval_mode = "default";
	capability = issue();
	const nlohmann::json yolo_goal = call(capability, "policy-yolo", "goal_get");
	UAM_ASSERT(yolo_goal.value("ok", false));
	UAM_ASSERT(yolo_goal["result"].value("mutationToolsEnabled", false));
	UAM_ASSERT_EQ(yolo_goal["result"].value("mutationPolicy", ""), std::string("yoloAutoApprove"));
	AgentRun unrelated_root_run;
	unrelated_root_run.id = "unrelated-root-run";
	unrelated_root_run.root_chat_id = chat_id;
	unrelated_root_run.status = "queued";
	app.agent_runs.push_back(unrelated_root_run);
	UAM_ASSERT(!call(capability, "unrelated-run", "agent_status",
	                 {{"runId", unrelated_root_run.id}}).value("ok", true));
	const nlohmann::json created = call(capability, "create-1", "goal_create",
	                                    {{"objective", "Finish the bounded task."},
	                                     {"idempotencyKey", "goal-once"}});
	UAM_ASSERT(created.value("ok", false));
	const Goal* goal = uam::GoalService::FindActiveGoal(app, chat_id);
	UAM_ASSERT(goal != nullptr);
	UAM_ASSERT_EQ(goal->creator, std::string("model"));
	UAM_ASSERT_EQ(goal->creator_provider_id, std::string("gemini-cli"));
	UAM_ASSERT_EQ(goal->creator_agent_id, std::string("build"));
	UAM_ASSERT_EQ(goal->token_budget, static_cast<int64_t>(200000));
	UAM_ASSERT_EQ(goal->execution_owner, std::string("uam"));
	UAM_ASSERT(!call(capability, "create-1", "goal_get").value("ok", true));
	UAM_ASSERT(!call(capability, "create-2", "goal_create",
	                 {{"objective", "Replay."}, {"idempotencyKey", "goal-once"}}).value("ok", true));
	UAM_ASSERT(!call(capability, "cross-chat", "goal_get", {{"chatId", "another-chat"}}).value("ok", true));
	UAM_ASSERT(!call(capability, "oversized", "goal_create",
	                 {{"objective", std::string(70U * 1024U, 'x')},
	                  {"idempotencyKey", "too-large"}}).value("ok", true));
	UAM_ASSERT(!call(capability, "lifecycle", "goal_complete").value("ok", true));
	UAM_ASSERT_EQ(uam::GoalService::FindActiveGoal(app, chat_id)->status, GoalStatus::Active);

	const std::vector<ChatSession> persisted = ChatRepository::LoadLocalChats(temp.root);
	const auto loaded = std::ranges::find(persisted, chat_id, &ChatSession::id);
	UAM_ASSERT(loaded != persisted.end());
	UAM_ASSERT_EQ(loaded->goals.front().creator, std::string("model"));
	UAM_ASSERT(!loaded->goals.front().creator_request_key_hash.empty());
	UAM_ASSERT(!loaded->uam_control_audit.empty());
	Goal* completed_goal = uam::GoalService::FindGoalById(app, chat_id, goal->id);
	UAM_ASSERT(completed_goal != nullptr);
	completed_goal->last_blocker = "Prior blocker";
	completed_goal->last_diagnostic = "verified_terminal_state";
	completed_goal->last_verification = "Focused native test passed";
	completed_goal->current_step = "Final verification";
	completed_goal->completed_items = {"Implemented fix", "Ran focused test"};
	completed_goal->remaining_items = {"Final verification"};
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat_id, goal->id, GoalStatus::Complete));
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, app.chats.front()));
	capability = issue();
	const nlohmann::json terminal_goal_response = call(capability, "terminal-goal-get", "goal_get");
	UAM_ASSERT(terminal_goal_response.value("ok", false));
	const nlohmann::json& terminal_goal = terminal_goal_response["result"]["goal"];
	UAM_ASSERT_EQ(terminal_goal.value("status", ""), std::string("complete"));
	UAM_ASSERT_EQ(terminal_goal.value("lastBlocker", ""), std::string(""));
	UAM_ASSERT_EQ(terminal_goal.value("lastDiagnostic", ""), std::string("verified_terminal_state"));
	UAM_ASSERT_EQ(terminal_goal.value("lastVerification", ""), std::string("Focused native test passed"));
	UAM_ASSERT_EQ(terminal_goal.value("currentStep", ""), std::string(""));
	UAM_ASSERT_EQ(terminal_goal["completedItems"].size(), static_cast<std::size_t>(2));
	UAM_ASSERT(terminal_goal["remainingItems"].empty());
	UAM_ASSERT(!call(capability, "durable-idempotency", "goal_create",
	                 {{"objective", "Must not replay after capability rotation."},
	                  {"idempotencyKey", "goal-once"}}).value("ok", true));

	capability = issue();
	for (int index = 0; index < 30; ++index)
	{
		const nlohmann::json response = call(capability, "rate-" + std::to_string(index), "goal_get", nlohmann::json::object(), 2000000);
		if (!response.value("ok", false))
		{
			const std::string detail = response.dump();
			uam_test::Fail(detail.c_str(), __FILE__, __LINE__);
		}
	}
	UAM_ASSERT(!call(capability, "rate-over", "goal_get", nlohmann::json::object(), 2000000).value("ok", true));

	capability = issue();
	app.uam_control_capabilities.front().expires_at_epoch_ms = 2999999;
	const nlohmann::json expired = call(capability, "expired", "goal_get", nlohmann::json::object(), 3000000);
	UAM_ASSERT(!expired.value("ok", true));
	UAM_ASSERT(expired.value("error", "").find("Ask the user to send a message in this chat") != std::string::npos);
	capability = issue();
	uam::UamControlService::RevokeForSession(app, *raw_session);
	UAM_ASSERT(!call(capability, "revoked", "goal_get").value("ok", true));

	capability = issue();
	const std::filesystem::path overflow_directory = app.uam_control_capabilities.front().directory;
	for (int index = 0; index < 33; ++index)
	{
		UAM_ASSERT(uam::io::WriteTextFile(
		    overflow_directory / "requests" / ("queued-" + std::to_string(index) + ".json"), "{}"));
	}
	UAM_ASSERT(uam::UamControlService::ProcessPendingRequests(app));
	UAM_ASSERT(app.uam_control_capabilities.empty());
	UAM_ASSERT(raw_session->uam_control_capability_id.empty());
	UAM_ASSERT(!std::filesystem::exists(overflow_directory));

	capability = issue();
	const std::filesystem::path stale_directory = app.uam_control_capabilities.front().directory;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	UAM_ASSERT(app.uam_control_capabilities.empty());
	UAM_ASSERT(raw_session->uam_control_capability_id.empty());
	UAM_ASSERT(!std::filesystem::exists(stale_directory));
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlComputerUseRequiresVisibleGuiApproval)
{
	TempDir temp("uam-control-computer-use-approval");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", "opencode-cli");
	chat.id = "chat-computer-use-approval";
	chat.uam_control_enabled = true;
	chat.execution_host_id = "local";
	// David's exception to "YOLO has no checks": Computer Use still waits for the user's card on YOLO.
	chat.command_safety_tier = "yolo";
	const std::string chat_id = chat.id;
	chat.messages.push_back(Message{MessageRole::User, "Open Safari for my task."});
	chat.messages.back().created_at = "owned-user-turn";
	app.chats.push_back(std::move(chat));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat_id;
	session->provider_id = "opencode-cli";
	session->running = session->processing = true;
	session->turn_serial = 1;
	session->turn_first_user_message_index = session->turn_user_message_index = 0;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));

	nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(
	    app, *raw_session, app.chats.front(), "session/new", setup, &error));
	UAM_ASSERT_EQ(app.uam_control_capabilities.size(), static_cast<std::size_t>(1));
	const std::string capability_id = app.uam_control_capabilities.front().id;
	const std::filesystem::path capability_directory = app.uam_control_capabilities.front().directory;
	const int64_t now = uam::time::SystemEpochMillisecondsNow();
	const nlohmann::json request = {
	    {"requestId", "computer-use-deny"},
	    {"method", "computer_use_request"},
	    {"arguments", {{"reason", "The task needs a visible browser."}}},
	};
	const nlohmann::json pending = uam::UamControlService::HandleRequestForTests(
	    app, capability_id, request, now);
	UAM_ASSERT(pending.value("pendingApproval", false));
	UAM_ASSERT(!app.chats.front().computer_use_enabled);
	const std::optional<uam::AcpPendingUserInputState> question =
	    uam::UamControlService::PendingApprovalForChat(app, chat_id);
	UAM_ASSERT(question.has_value());
	UAM_ASSERT_EQ(question->questions.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(question->questions.front().id, std::string("computerUse"));
	UAM_ASSERT_EQ(question->questions.front().options.size(), static_cast<std::size_t>(2));
	UAM_ASSERT(question->request_id_json.find("uam-control:") == 0);

	std::map<std::string, std::vector<std::string>> wrong_answer{{"computerUse", {"Allow"}}};
	UAM_ASSERT(!uam::UamControlService::ResolveApproval(
	    app, "another-chat", question->request_id_json, wrong_answer, &error));
	UAM_ASSERT(!uam::UamControlService::ResolveApproval(
	    app, chat_id, question->request_id_json,
	    {{"computerUse", {"Not an approval"}}}, &error));
	UAM_ASSERT(uam::UamControlService::ResolveApproval(
	    app, chat_id, question->request_id_json,
	    {{"computerUse", {"Deny"}}}, &error));
	UAM_ASSERT(!app.chats.front().computer_use_enabled);
	std::string denied_text;
	UAM_ASSERT(uam::io::TryReadTextFile(
	    capability_directory / "responses" / "computer-use-deny.json", denied_text));
	const nlohmann::json denied = nlohmann::json::parse(denied_text);
	UAM_ASSERT(!denied.value("ok", true));
	UAM_ASSERT(denied.value("error", "").find("denied") != std::string::npos);

	setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(
	    app, *raw_session, app.chats.front(), "session/new", setup, &error));
	UAM_ASSERT_EQ(app.uam_control_capabilities.size(), static_cast<std::size_t>(1));
	const std::filesystem::path allow_directory = app.uam_control_capabilities.front().directory;
	nlohmann::json allow_request = request;
	allow_request["requestId"] = "computer-use-allow";
	UAM_ASSERT(uam::io::WriteTextFile(
	    allow_directory / "requests" / "computer-use-allow.json",
	    uam::UamControlService::SignRequestForTests(allow_request, app.uam_control_capabilities.front().request_key).dump()));
	UAM_ASSERT(uam::UamControlService::ProcessPendingRequests(app));
	UAM_ASSERT(!app.chats.front().computer_use_enabled);
	const std::optional<uam::AcpPendingUserInputState> allow_question =
	    uam::UamControlService::PendingApprovalForChat(app, chat_id);
	UAM_ASSERT(allow_question.has_value());
	UAM_ASSERT(!uam::UamControlService::ResolveApproval(
	    app, chat_id, allow_question->request_id_json,
	    {{"computerUse", {"Allow", "Deny"}}}, &error));
	UAM_ASSERT(uam::UamControlService::ResolveApproval(
	    app, chat_id, allow_question->request_id_json,
	    {{"computerUse", {"Allow"}}}, &error));
	UAM_ASSERT(app.chats.front().computer_use_enabled);
	std::string allowed_text;
	UAM_ASSERT(uam::io::TryReadTextFile(
	    allow_directory / "responses" / "computer-use-allow.json", allowed_text));
	const nlohmann::json allowed = nlohmann::json::parse(allowed_text);
	UAM_ASSERT(allowed.value("ok", false));
	UAM_ASSERT(allowed["result"].value("enabled", false));
	UAM_ASSERT(app.chats.front().uam_control_audit.size() >= static_cast<std::size_t>(2));
	const std::vector<ChatSession> persisted = ChatRepository::LoadLocalChats(temp.root);
	const auto persisted_chat = std::ranges::find(persisted, chat_id, &ChatSession::id);
	UAM_ASSERT(persisted_chat != persisted.end());
	UAM_ASSERT(persisted_chat->uam_control_audit.size() >= static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(persisted_chat->uam_control_audit.back().method,
	              std::string("computer_use_request"));
	UAM_ASSERT_EQ(persisted_chat->uam_control_audit.back().result, std::string("ok"));

	// An approval waits until it is answered: one asked long ago is still pending and still answerable.
	const nlohmann::json old_request = {
	    {"requestId", "computer-use-old"}, {"method", "computer_use_request"},
	    {"arguments", {{"reason", "This request waits for the user for as long as it takes."}}},
	};
	app.chats.front().computer_use_enabled = false;
	UAM_ASSERT(uam::UamControlService::HandleRequestForTests(
	    app, app.uam_control_capabilities.front().id, old_request, now - 3600000)
	               .value("pendingApproval", false));
	(void)uam::UamControlService::ProcessPendingRequests(app);
	const auto old_question = uam::UamControlService::PendingApprovalForChat(app, chat_id);
	UAM_ASSERT(old_question.has_value());
	UAM_ASSERT(!fs::exists(allow_directory / "responses" / "computer-use-old.json"));
	UAM_ASSERT(uam::UamControlService::ResolveApproval(
	    app, chat_id, old_question->request_id_json, {{"computerUse", {"Deny"}}}, &error));
	std::string old_text;
	UAM_ASSERT(uam::io::TryReadTextFile(allow_directory / "responses" / "computer-use-old.json", old_text));
	UAM_ASSERT(nlohmann::json::parse(old_text).value("error", "").find("denied") != std::string::npos);

	uam::AppState remote_app;
	remote_app.data_root = temp.root / "remote";
	ChatSession remote_chat = ChatDomainService().CreateNewChat("", "opencode-cli");
	remote_chat.id = "chat-computer-use-remote";
	remote_chat.execution_host_id = "ssh-test";
	remote_chat.uam_control_enabled = true;
	remote_app.chats.push_back(std::move(remote_chat));
	auto remote_session = std::make_unique<uam::AcpSessionState>();
	remote_session->chat_id = "chat-computer-use-remote";
	remote_session->provider_id = "opencode-cli";
	remote_session->running = true;
	uam::AcpSessionState* raw_remote_session = remote_session.get();
	remote_app.acp_sessions.push_back(std::move(remote_session));
	UAM_ASSERT(uam::UamControlService::Initialize(remote_app, &error));
	setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(
	    remote_app, *raw_remote_session, remote_app.chats.front(), "session/new", setup, &error));
	const nlohmann::json remote_rejected = uam::UamControlService::HandleRequestForTests(
	    remote_app, remote_app.uam_control_capabilities.front().id,
	    {{"requestId", "remote-computer-use"}, {"method", "computer_use_request"},
     {"arguments", {{"reason", "Remote must be rejected."}}}}, now);
	UAM_ASSERT(!remote_rejected.value("ok", true));
	// SSH chats are never offered Computer Use, so the manager refuses it before evaluating the request.
	UAM_ASSERT_EQ(remote_rejected.value("error", ""), std::string("This UAM tool is not available in this session."));
	UAM_ASSERT(!remote_app.chats.front().computer_use_enabled);

	uam::UamControlService::Shutdown(remote_app);
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlGoalApprovalAndChildComputerUseScope)
{
	TempDir temp("uam-control-goal-and-child-approval");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession root = ChatDomainService().CreateNewChat("", "opencode-cli");
	root.id = "chat-goal-approval-root";
	root.uam_control_enabled = true;
	root.execution_host_id = "local";
	const std::string root_id = root.id;
	app.chats.push_back(std::move(root));
	auto root_session = std::make_unique<uam::AcpSessionState>();
	root_session->chat_id = root_id;
	root_session->provider_id = "opencode-cli";
	root_session->running = true;
	uam::AcpSessionState* raw_root_session = root_session.get();
	app.acp_sessions.push_back(std::move(root_session));
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));

	auto append_server = [&](uam::AcpSessionState& session, const ChatSession& chat) {
		nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
		UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(
		    app, session, chat, "session/new", setup, &error));
		const auto capability = std::ranges::find(app.uam_control_capabilities, chat.id,
		                                          &uam::UamControlCapability::session_chat_id);
		UAM_ASSERT(capability != app.uam_control_capabilities.end());
		return capability->id;
	};
	const std::string goal_capability = append_server(*raw_root_session, app.chats.front());
	const std::filesystem::path goal_directory = std::ranges::find(
	    app.uam_control_capabilities, root_id, &uam::UamControlCapability::session_chat_id)->directory;
	const int64_t now = uam::time::SystemEpochMillisecondsNow();
	const nlohmann::json goal_request = {
	    {"requestId", "goal-approval"},
	    {"method", "goal_create"},
	    {"arguments", {{"objective", "Finish the bounded task."}, {"idempotencyKey", "goal-approval-once"}}},
	};
	const nlohmann::json pending_goal = uam::UamControlService::HandleRequestForTests(
	    app, goal_capability, goal_request, now);
	UAM_ASSERT(pending_goal.value("pendingApproval", false));
	UAM_ASSERT(uam::GoalService::FindActiveGoal(app, root_id) == nullptr);
	const std::optional<uam::AcpPendingUserInputState> goal_question =
	    uam::UamControlService::PendingApprovalForChat(app, root_id);
	UAM_ASSERT(goal_question.has_value());
	UAM_ASSERT_EQ(goal_question->questions.front().id, std::string("goalCreate"));
	const nlohmann::json pending_serialized = uam::StateSerializer::Serialize(app, true);
	UAM_ASSERT_EQ(pending_serialized["chats"][0]["acpSession"]["pendingUserInput"]["attentionKind"],
	              std::string("question"));
	UAM_ASSERT_EQ(pending_serialized["chats"][0]["acpSession"]["pendingUserInput"]["questions"][0]["id"],
	              std::string("goalCreate"));
	UAM_ASSERT(uam::UamControlService::ResolveApproval(
	    app, root_id, goal_question->request_id_json,
	    {{"goalCreate", {"Allow"}}}, &error));
	const Goal* goal = uam::GoalService::FindActiveGoal(app, root_id);
	UAM_ASSERT(goal != nullptr);
	UAM_ASSERT_EQ(goal->objective, std::string("Finish the bounded task."));
	const nlohmann::json resolved_serialized = uam::StateSerializer::Serialize(app, true);
	UAM_ASSERT(resolved_serialized["chats"][0]["acpSession"]["pendingUserInput"].is_null());
	std::string goal_response_text;
	UAM_ASSERT(uam::io::TryReadTextFile(
	    goal_directory / "responses" / "goal-approval.json", goal_response_text));
	UAM_ASSERT(nlohmann::json::parse(goal_response_text).value("ok", false));
	UAM_ASSERT(!app.chats.front().uam_control_audit.empty());
	UAM_ASSERT_EQ(app.chats.front().uam_control_audit.back().method, std::string("goal_create"));

	app.chats.front().approval_mode = "plan";
	const std::string plan_capability = append_server(*raw_root_session, app.chats.front());
	const nlohmann::json plan_rejected = uam::UamControlService::HandleRequestForTests(
	    app, plan_capability,
	    {{"requestId", "goal-plan"}, {"method", "goal_create"},
	     {"arguments", {{"objective", "Must not run."}, {"idempotencyKey", "goal-plan"}}}}, now);
	UAM_ASSERT(!plan_rejected.value("ok", true));
	UAM_ASSERT(plan_rejected.value("error", "").find("Plan") != std::string::npos);
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());

	ChatSession child = ChatDomainService().CreateNewChat("", "opencode-cli");
	child.id = "chat-goal-approval-child";
	child.uam_control_enabled = true;
	child.execution_host_id = "local";
	child.agent_run_id = "child-run";
	const std::string child_id = child.id;
	child.messages.push_back(Message{MessageRole::User, "Inspect Safari for the delegated task."});
	child.messages.back().created_at = "owned-child-user-turn";
	app.chats.push_back(std::move(child));
	AgentRun child_run;
	child_run.id = "child-run";
	child_run.root_chat_id = root_id;
	child_run.transcript_chat_id = child_id;
	child_run.status = "running";
	app.agent_runs.push_back(std::move(child_run));
	auto child_session = std::make_unique<uam::AcpSessionState>();
	child_session->chat_id = child_id;
	child_session->provider_id = "opencode-cli";
	child_session->running = child_session->processing = true;
	child_session->turn_serial = 1;
	child_session->turn_first_user_message_index = child_session->turn_user_message_index = 0;
	uam::AcpSessionState* raw_child_session = child_session.get();
	app.acp_sessions.push_back(std::move(child_session));
	app.chats.front().approval_mode = "default";
	const std::string child_capability = append_server(*raw_child_session, app.chats.back());
	const nlohmann::json child_request = {
	    {"requestId", "child-computer-use"},
	    {"method", "computer_use_request"},
	    {"arguments", {{"reason", "The child task needs browser control."}}},
	};
	const nlohmann::json child_pending = uam::UamControlService::HandleRequestForTests(
	    app, child_capability, child_request, now);
	UAM_ASSERT(child_pending.value("pendingApproval", false));
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	const std::optional<uam::AcpPendingUserInputState> child_question =
	    uam::UamControlService::PendingApprovalForChat(app, child_id);
	UAM_ASSERT(child_question.has_value());
	UAM_ASSERT_EQ(child_question->questions.front().id, std::string("computerUse"));
	UAM_ASSERT(uam::UamControlService::ResolveApproval(
	    app, child_id, child_question->request_id_json,
	    {{"computerUse", {"Allow"}}}, &error));
	UAM_ASSERT(app.chats.back().computer_use_enabled);
	UAM_ASSERT(!app.chats.front().computer_use_enabled);

	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlRefusesGoalCreationFromManagedSubagents)
{
	TempDir temp("uam-control-subagent-goal");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession root = ChatDomainService().CreateNewChat("", "opencode-cli");
	root.id = "chat-subagent-goal-root";
	root.uam_control_enabled = true;
	root.execution_host_id = "local";
	const std::string root_id = root.id;
	app.chats.push_back(std::move(root));
	ChatSession child = ChatDomainService().CreateNewChat("", "opencode-cli");
	child.id = "chat-subagent-goal-child";
	child.uam_control_enabled = true;
	child.execution_host_id = "local";
	child.agent_run_id = "subagent-goal-run";
	app.chats.push_back(std::move(child));
	AgentRun run;
	run.id = "subagent-goal-run";
	run.root_chat_id = root_id;
	run.transcript_chat_id = "chat-subagent-goal-child";
	run.status = "running";
	app.agent_runs.push_back(std::move(run));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-subagent-goal-child";
	session->provider_id = "opencode-cli";
	session->running = session->processing = true;
	session->turn_serial = 1;
	// A write agent, so only the subagent rule can refuse it.
	session->active_uam_agent_workspace_access = "write";
	uam::AcpSessionState& raw = *session;
	app.acp_sessions.push_back(std::move(session));
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, raw, app.chats.back(), "session/new", setup, &error));
	uam::UamControlCapability& capability = app.uam_control_capabilities.back();
	// The capability acts on the root chat, which is why a subagent goal would land on the parent.
	UAM_ASSERT_EQ(capability.chat_id, root_id);
	UAM_ASSERT(uam::UamControlService::HiddenToolsForTests(setup["params"]["mcpServers"].back()).find("goal_create") != std::string::npos);
	const std::string capability_id = capability.id;
	const int64_t now = uam::time::SystemEpochMillisecondsNow();
	const auto find_capability = [&]() -> uam::UamControlCapability&
	{ return *std::ranges::find(app.uam_control_capabilities, capability_id, &uam::UamControlCapability::id); };
	const auto call = [&](const std::string& id, const std::string& method, nlohmann::json arguments)
	{ return uam::UamControlService::HandleRequestForTests(app, capability_id, {{"requestId", id}, {"method", method}, {"arguments", std::move(arguments)}}, now); };

	// Refused before an approval card is shown, and refused in YOLO, where it would otherwise run at once. The session
	// does not list goal_create, so the manager refuses it as a hidden tool before the subagent rule is reached.
	for (const std::string tier : {"off", "yolo"})
	{
		app.chats.front().command_safety_tier = tier;
		const nlohmann::json refused = call("subagent-goal-" + tier, "goal_create", {{"objective", "Drive the parent."}, {"idempotencyKey", "subagent-" + tier}});
		UAM_ASSERT(!refused.value("ok", true) && !refused.value("pendingApproval", false));
		UAM_ASSERT_EQ(refused.value("error", ""), std::string("This UAM tool is not available in this session."));
		UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
		UAM_ASSERT(app.chats.front().goals.empty());
		const nlohmann::json goal = call("subagent-goal-get-" + tier, "goal_get", nlohmann::json::object());
		UAM_ASSERT(!goal["result"].value("agentGoalManagementEnabled", true));
		UAM_ASSERT_EQ(goal["result"].value("goalCreationPolicy", ""), std::string("disabled"));
	}

	// An approval queued before this rule cannot create the goal either: Allow answers the agent with the refusal.
	app.chats.front().command_safety_tier = "off";
	find_capability().pending_approval =
	    uam::UamControlCapability::PendingApproval{.request_id = "queued-subagent-goal", .method = "goal_create", .objective = "Drive the parent.", .idempotency_key = "queued-subagent-goal"};
	const std::optional<uam::AcpPendingUserInputState> question = uam::UamControlService::PendingApprovalForChat(app, root_id);
	UAM_ASSERT(question.has_value());
	UAM_ASSERT(uam::UamControlService::ResolveApproval(app, root_id, question->request_id_json, {{"goalCreate", {"Allow"}}}, &error));
	UAM_ASSERT(app.chats.front().goals.empty());
	UAM_ASSERT(uam::GoalService::FindActiveGoal(app, root_id) == nullptr);
	std::string response;
	UAM_ASSERT(uam::io::TryReadTextFile(find_capability().directory / "responses" / "queued-subagent-goal.json", response));
	UAM_ASSERT_EQ(nlohmann::json::parse(response).value("error", ""), std::string("Managed subagents cannot create goals."));

	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlListsOnlyToolsTheSessionCanUse)
{
	TempDir temp("uam-control-tool-gating");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession root = ChatDomainService().CreateNewChat("", "opencode-cli");
	root.id = "chat-tool-gating";
	root.uam_control_enabled = true;
	root.execution_host_id = "local";
	app.chats.push_back(std::move(root));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = app.chats.front().id;
	session->provider_id = "opencode-cli";
	session->running = true;
	uam::AcpSessionState& raw = *session;
	app.acp_sessions.push_back(std::move(session));
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	nlohmann::json last_server;
	const auto hidden_for = [&](uam::AcpSessionState& target) {
		nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
		UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, target, app.chats.front(), "session/new", setup, &error));
		last_server = setup["params"]["mcpServers"].back();
		return uam::UamControlService::HiddenToolsForTests(last_server);
	};
	const auto names = [](const nlohmann::json& tools) {
		std::vector<std::string> out;
		for (const nlohmann::json& tool : tools) out.push_back(tool.value("name", ""));
		return out;
	};

	// Every listed tool explains itself; the old placeholder is gone.
	for (const nlohmann::json& tool : uam::UamControlService::ToolDefinitionsForTests())
		UAM_ASSERT(!tool.value("description", "").empty() && tool.value("description", "") != "Bounded UAM control operation.");

	// A local root build chat keeps every tool.
	UAM_ASSERT_EQ(hidden_for(raw), std::string(UAM_ENABLE_COMPUTER_USE ? "" : "computer_use_request"));
	UAM_ASSERT_EQ(uam::UamControlService::ToolDefinitionsForTests("").size(), std::size_t{27});
	// SVN through Git (#521): the preview is read-only; pull and publish change SVN and ask below YOLO.
	for (const std::string name : {"svn_publish_preview", "svn_pull", "svn_publish"})
		UAM_ASSERT(uam::ranges::Contains(names(uam::UamControlService::ToolDefinitionsForTests("")), name));

	// A chat started by another chat cannot start chats, so chat_create is not offered.
	app.chats.front().created_by_chat_id = "creator";
	std::string hidden = hidden_for(raw);
	UAM_ASSERT(hidden.find("chat_create") != std::string::npos && hidden.find("agent_") == std::string::npos);
	UAM_ASSERT(!uam::ranges::Contains(names(uam::UamControlService::ToolDefinitionsForTests(hidden)), "chat_create"));
	// handoff is chat_create, so it is hidden with it; such a chat may still send an approved chat_message.
	UAM_ASSERT(hidden.find("handoff") != std::string::npos && hidden.find("chat_message") == std::string::npos);
	app.chats.front().created_by_chat_id.clear();

	// A read-only agent loses mutations and Computer Use; Plan-mode switching stays a server-side check.
	raw.active_uam_agent_workspace_access = "read";
	hidden = hidden_for(raw);
	for (const std::string name : {"agent_cancel", "goal_create", "chat_create", "computer_use_request", "secret_request", "chat_message", "handoff"})
		UAM_ASSERT(hidden.find(name) != std::string::npos);
	UAM_ASSERT(hidden.find("agent_delegate") == std::string::npos);
	// A read-only agent cannot ask to change SVN, but may still list what a publish would write.
	{
		const std::vector<std::string> offered = names(uam::UamControlService::ToolDefinitionsForTests(hidden));
		UAM_ASSERT(!uam::ranges::Contains(offered, "svn_pull") && !uam::ranges::Contains(offered, "svn_publish"));
		UAM_ASSERT(uam::ranges::Contains(offered, "svn_publish_preview"));
	}
	// Read-only insight stays available to a read-only agent.
	UAM_ASSERT(hidden.find("usage_report") == std::string::npos && hidden.find("worktree_status") == std::string::npos &&
	           hidden.find("memory_search") == std::string::npos);
	// A missing workspace access counts as read-only too.
	raw.active_uam_agent_workspace_access.clear();
	UAM_ASSERT(hidden_for(raw).find("goal_create") != std::string::npos);
	raw.active_uam_agent_workspace_access = "write";

	// A goal reviewer gets no UAM tools; the worker that follows keeps them.
	raw.goal_review_turn = true;
	UAM_ASSERT(uam::UamControlService::ToolDefinitionsForTests(hidden_for(raw)).empty());
	// The real stdio server must refuse even a read-only call hidden by the reviewer's launch setup.
	// No initialized notification is sent, so this probes list/call filtering without starting manager work.
	std::vector<std::pair<std::string, std::string>> environment;
	for (const auto& entry : last_server["env"])
		environment.emplace_back(entry.value("name", ""), entry.value("value", ""));
	auto& process_service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields process;
	const std::string input = nlohmann::json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}}.dump() + "\n" +
	    nlohmann::json{{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/call"},
	                   {"params", {{"name", "goal_get"}, {"arguments", nlohmann::json::object()}}}}.dump() + "\n";
	UAM_ASSERT(process_service.StartStdioProcess(process, temp.root,
	    {process_service.ResolveCurrentExecutablePath().string(), "--uam-test-control-mcp"}, &error, environment));
	struct StopServer
	{
		uam::platform::StdioProcessPlatformFields& process;
		~StopServer()
		{
			auto& service = PlatformServicesFactory::Instance().process_service;
			service.StopStdioProcess(process, true);
			service.CloseStdioProcessHandles(process);
		}
	} stop_server{process};
	UAM_ASSERT(process_service.WriteToStdioProcess(process, input.data(), input.size(), &error));
	process_service.CloseStdioProcessInput(process);
	std::string output;
	bool server_exited = false;
	int server_exit_code = -1;
	char buffer[4096];
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (std::chrono::steady_clock::now() < deadline)
	{
		const auto read = process_service.ReadStdioProcessStdout(process, buffer, sizeof(buffer), &error);
		if (read > 0) output.append(buffer, static_cast<std::size_t>(read));
		server_exited = process_service.PollStdioProcessExited(process, &server_exit_code);
		if (server_exited && read <= 0) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(server_exited);
	UAM_ASSERT_EQ(server_exit_code, 0);
	std::istringstream replies(output);
	std::string line;
	UAM_ASSERT(static_cast<bool>(std::getline(replies, line)));
	UAM_ASSERT(nlohmann::json::parse(line)["result"]["tools"].empty());
	UAM_ASSERT(static_cast<bool>(std::getline(replies, line)));
	const auto refused = nlohmann::json::parse(line);
	UAM_ASSERT_EQ(refused["error"]["code"].get<int>(), -32602);
	UAM_ASSERT_EQ(refused["error"]["message"].get<std::string>(), std::string("This UAM tool is not available in this session."));
	UAM_ASSERT(fs::is_empty(app.uam_control_capabilities.back().directory / "requests"));
	raw.goal_review_turn = false;
	// A local root chat also gets the three SVN through Git tools (#521).
	UAM_ASSERT_EQ(uam::UamControlService::ToolDefinitionsForTests(hidden_for(raw)).size(), std::size_t{UAM_ENABLE_COMPUTER_USE ? 27 : 26});

	// A temporary side chat cannot watch pull requests, schedule follow-ups or notify, so it is not offered those tools.
	app.chats.front().temporary_parent_chat_id = "parent";
	hidden = hidden_for(raw);
	UAM_ASSERT(hidden.find("pr_watch") != std::string::npos && hidden.find("pr_unwatch") != std::string::npos);
	UAM_ASSERT(hidden.find("schedule") != std::string::npos && hidden.find("notify") != std::string::npos);
	UAM_ASSERT(hidden.find("secret_request") != std::string::npos);
	UAM_ASSERT(hidden.find("chat_message") != std::string::npos && hidden.find("handoff") != std::string::npos);
	app.chats.front().temporary_parent_chat_id.clear();

	// Automation chats have no one to type a secret; Plan mode keeps it behind its one-time Allow.
	app.chats.front().automation_token_id = "token";
	UAM_ASSERT(hidden_for(raw).find("secret_request") != std::string::npos);
	app.chats.front().automation_token_id.clear();
	app.chats.front().approval_mode = "plan";
	UAM_ASSERT(hidden_for(raw).find("secret_request") == std::string::npos);
	app.chats.front().approval_mode = "default";

	// CLI View cannot show HTML views or hold an agent wait.
	app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
	nlohmann::json server;
	UAM_ASSERT(uam::UamControlService::PrepareTerminalMcpServer(app, *app.cli_terminals.back(), app.chats.front(), server, error));
	const std::vector<std::string> cli_tools = names(uam::UamControlService::ToolDefinitionsForTests(uam::UamControlService::HiddenToolsForTests(server)));
	for (const std::string name : {"agent_wait", "html_view_preview", "html_view_publish"})
		UAM_ASSERT(!uam::ranges::Contains(cli_tools, name));
	UAM_ASSERT(uam::ranges::Contains(cli_tools, "user_question"));
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlCliViewKeepsAManagedChildsNarrowedAccess)
{
	TempDir temp("uam-control-cli-child-access");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession root = ChatDomainService().CreateNewChat("", "opencode-cli");
	root.id = "chat-cli-root";
	root.uam_control_enabled = true;
	root.execution_host_id = "local";
	root.approval_mode = "default";
	root.uam_agent_id = "build";
	ChatSession child = root;
	child.id = "chat-cli-child";
	child.agent_run_id = "run-cli-child";
	app.chats = {root, child};
	AgentRun run;
	run.id = child.agent_run_id;
	run.root_chat_id = root.id;
	run.transcript_chat_id = child.id;
	run.agent_id = "build";
	run.provider_id = "opencode-cli";
	run.effective_workspace_access = "read"; // Narrowed by a read-only parent, although build itself may write.
	run.status = "running";
	app.agent_runs.push_back(run);
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	const auto hidden_for_child = [&]() {
		app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
		nlohmann::json server;
		UAM_ASSERT(uam::UamControlService::PrepareTerminalMcpServer(app, *app.cli_terminals.back(), app.chats.back(), server, error));
		UAM_ASSERT(app.cli_terminals.back()->uam_control_session != nullptr);
		return std::pair{uam::UamControlService::HiddenToolsForTests(server), app.cli_terminals.back()->uam_control_session->active_uam_agent_workspace_access};
	};
	// The run's read-only access holds in CLI View: no secret_request, cancellation or goals.
	auto [hidden, access] = hidden_for_child();
	UAM_ASSERT_EQ(access, std::string("read"));
	for (const std::string name : {"secret_request", "agent_cancel", "goal_create", "chat_create"})
		UAM_ASSERT(hidden.find(name) != std::string::npos);
	// A run with write access keeps it; a missing run counts as read-only.
	app.agent_runs.front().effective_workspace_access = "write";
	std::tie(hidden, access) = hidden_for_child();
	UAM_ASSERT_EQ(access, std::string("write"));
	UAM_ASSERT(hidden.find("secret_request") == std::string::npos);
	app.agent_runs.clear();
	app.chats.back().agent_run_id = "run-missing";
	std::tie(hidden, access) = hidden_for_child();
	UAM_ASSERT_EQ(access, std::string("read"));
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlManagerRefusesToolsTheSessionWasNotOffered)
{
	TempDir temp("uam-control-manager-hidden-tools");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession root = ChatDomainService().CreateNewChat("", "opencode-cli");
	root.id = "chat-manager-hidden-tools";
	root.uam_control_enabled = true;
	root.execution_host_id = "local";
	root.approval_mode = "default";
	app.chats.push_back(std::move(root));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = app.chats.front().id;
	session->provider_id = "opencode-cli";
	session->running = true;
	session->active_uam_agent_workspace_access = "write";
	uam::AcpSessionState& raw = *session;
	app.acp_sessions.push_back(std::move(session));
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	const int64_t now = uam::time::SystemEpochMillisecondsNow();
	const std::string refusal = "This UAM tool is not available in this session.";
	const auto call = [&](const std::string& capability, const std::string& id, const std::string& method, nlohmann::json arguments)
	{
		return uam::UamControlService::HandleRequestForTests(app, capability, {{"requestId", id}, {"method", method}, {"arguments", std::move(arguments)}}, now);
	};
	const nlohmann::json html = {{"title", "Check"}, {"html", "<!doctype html><title>x</title><p>x</p>"}};
	const auto issue = [&]()
	{
		nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
		UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, raw, app.chats.front(), "session/new", setup, &error));
		return raw.uam_control_capability_id;
	};

	// A goal reviewer is offered no tools. Requests that bypass its tool server (for example signed with its key)
	// are refused by the manager too, including tools the read-only ceiling alone would have let through.
	raw.goal_review_turn = true;
	const std::string reviewer = issue();
	UAM_ASSERT_EQ(call(reviewer, "reviewer-delegate", "agent_delegate", {{"agentId", "plan"}, {"task", "Read the workspace."}}).value("error", ""), refusal);
	UAM_ASSERT_EQ(call(reviewer, "reviewer-question", "user_question", {{"question", "Proceed?"}}).value("error", ""), refusal);
	UAM_ASSERT_EQ(call(reviewer, "reviewer-preview", "html_view_preview", html).value("error", ""), refusal);
	UAM_ASSERT_EQ(call(reviewer, "reviewer-publish", "html_view_publish", html).value("error", ""), refusal);
	UAM_ASSERT_EQ(call(reviewer, "reviewer-list", "agent_list", nlohmann::json::object()).value("error", ""), refusal);
	UAM_ASSERT(app.agent_runs.empty());
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, app.chats.front().id).has_value());
	// Transport receipts are not tools and still reach the manager.
	UAM_ASSERT(call(reviewer, "reviewer-initialized", "_mcp_initialized", {{"connectionId", "reviewer-connection"}}).value("ok", false));
	// The list is fixed at launch: the review turn settling does not restore tools to the same capability.
	raw.goal_review_turn = false;
	UAM_ASSERT_EQ(call(reviewer, "reviewer-after", "html_view_preview", html).value("error", ""), refusal);

	// The worker's next session is offered its tools again and the manager serves them.
	const std::string worker = issue();
	UAM_ASSERT(worker != reviewer);
	UAM_ASSERT(call(worker, "worker-preview", "html_view_preview", html).value("ok", false));
	UAM_ASSERT(call(worker, "worker-question", "user_question", {{"question", "Proceed?"}}).value("pendingApproval", false));

	// A read-only agent is not offered goal_create, so the manager refuses it as unavailable rather than evaluating it.
	raw.active_uam_agent_workspace_access = "read";
	const std::string read_only = issue();
	UAM_ASSERT_EQ(call(read_only, "read-goal", "goal_create", {{"objective", "Change files"}, {"idempotencyKey", "read-goal"}}).value("error", ""), refusal);
	raw.active_uam_agent_workspace_access = "write";

	// CLI View hides the HTML view and wait tools; the manager refuses them for that terminal's capability.
	app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
	uam::CliTerminalState& terminal = *app.cli_terminals.back();
	nlohmann::json server;
	UAM_ASSERT(uam::UamControlService::PrepareTerminalMcpServer(app, terminal, app.chats.front(), server, error));
	terminal.running = true;
	const std::string cli = terminal.uam_control_session->uam_control_capability_id;
	UAM_ASSERT_EQ(call(cli, "cli-preview", "html_view_preview", html).value("error", ""), refusal);
	UAM_ASSERT_EQ(call(cli, "cli-wait", "agent_wait", {{"runId", "run-1"}}).value("error", ""), refusal);
	UAM_ASSERT(call(cli, "cli-skills", "skill_list", nlohmann::json::object()).value("ok", false));
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlToolServerSignsWithTheProviderEnvironmentKeyWhenTheReferenceIsNotExpanded)
{
	TempDir temp("uam-control-launch-key");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession root = ChatDomainService().CreateNewChat("", "opencode-cli");
	root.id = "chat-launch-key";
	root.uam_control_enabled = true;
	root.execution_host_id = "local";
	app.chats.push_back(std::move(root));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = app.chats.front().id;
	session->provider_id = "opencode-cli";
	session->running = true;
	session->active_uam_agent_workspace_access = "write";
	uam::AcpSessionState& raw = *session;
	app.acp_sessions.push_back(std::move(session));
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	struct ShutdownManager
	{
		uam::AppState& app;
		~ShutdownManager() { uam::UamControlService::Shutdown(app); }
	} shutdown{app};
	nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, raw, app.chats.front(), "session/new", setup, &error));
	// What a provider that passes its environment through, but does not expand the configuration's reference, starts.
	std::vector<std::pair<std::string, std::string>> environment;
	for (const auto& entry : setup["params"]["mcpServers"].back()["env"])
		environment.emplace_back(entry.value("name", ""), entry.value("name", "") == "UAM_CONTROL_REQUEST_KEY" ? std::string("${UAM_CONTROL_LAUNCH_KEY}") : entry.value("value", ""));
	environment.emplace_back("UAM_CONTROL_LAUNCH_KEY", app.uam_control_capabilities.back().request_key);
	auto& process_service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields process;
	UAM_ASSERT(process_service.StartStdioProcess(process, temp.root,
	    {process_service.ResolveCurrentExecutablePath().string(), "--uam-test-control-mcp"}, &error, environment));
	struct StopServer
	{
		uam::platform::StdioProcessPlatformFields& process;
		~StopServer()
		{
			auto& service = PlatformServicesFactory::Instance().process_service;
			service.StopStdioProcess(process, true);
			service.CloseStdioProcessHandles(process);
		}
	} stop_server{process};
	const std::string input = nlohmann::json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
	                                         {"params", {{"name", "goal_get"}, {"arguments", nlohmann::json::object()}}}}.dump() + "\n";
	UAM_ASSERT(process_service.WriteToStdioProcess(process, input.data(), input.size(), &error));
	std::string output;
	char buffer[4096];
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (output.find('\n') == std::string::npos && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(app);
		const auto read = process_service.ReadStdioProcessStdout(process, buffer, sizeof(buffer), &error);
		if (read > 0) output.append(buffer, static_cast<std::size_t>(read));
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(output.find('\n') != std::string::npos);
	const nlohmann::json reply = nlohmann::json::parse(output.substr(0, output.find('\n')));
	// A literal reference used as the key would be refused as unsigned; the inherited key is accepted.
	UAM_ASSERT_EQ(reply["result"]["isError"], nlohmann::json(false));
	UAM_ASSERT(nlohmann::json::parse(reply["result"]["content"][0]["text"].get<std::string>()).contains("goal"));
}

UAM_TEST(UamControlUsageReportCoversOnlyTheCallingChatAndKeepsMoneyOut)
{
	TempDir temp("uam-control-usage-report");
	uam::AppState app;
	app.data_root = temp.root;
	const auto message = [](MessageRole role, int input, int output, double cost)
	{
		Message value;
		value.role = role;
		value.tokens_input = input;
		value.tokens_output = output;
		value.estimated_cost_usd = cost;
		return value;
	};
	ChatSession chat = ChatDomainService().CreateNewChat("", "gemini-cli");
	chat.id = "usage-caller";
	chat.uam_control_enabled = true;
	chat.uam_agent_id = "plan";
	chat.execution_host_id = "local";
	chat.messages = {message(MessageRole::User, 0, 0, 0.0), message(MessageRole::Assistant, 1000, 200, 0.25),
	                 message(MessageRole::User, 0, 0, 0.0), message(MessageRole::Assistant, 3000, 400, 0.5)};
	app.chats.push_back(std::move(chat));
	// Neither an unrelated chat nor a child the caller delegated to is counted.
	ChatSession other = ChatDomainService().CreateNewChat("", "gemini-cli");
	other.id = "usage-other";
	other.messages = {message(MessageRole::Assistant, 900000, 900000, 99.0)};
	app.chats.push_back(std::move(other));
	ChatSession child = ChatDomainService().CreateNewChat("", "gemini-cli");
	child.id = "usage-child";
	child.uam_control_enabled = true;
	child.agent_run_id = "usage-run";
	child.messages = {message(MessageRole::Assistant, 70000, 7000, 7.0)};
	app.chats.push_back(std::move(child));
	AgentRun run;
	run.id = "usage-run";
	run.root_chat_id = "usage-caller";
	run.transcript_chat_id = "usage-child";
	run.status = "running";
	app.agent_runs.push_back(run);

	const auto start_session = [&](const std::string& chat_id)
	{
		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = chat_id;
		session->provider_id = "gemini-cli";
		session->running = true;
		session->active_uam_agent_id = "plan";
		session->active_uam_agent_workspace_access = "read";
		app.acp_sessions.push_back(std::move(session));
		return app.acp_sessions.back().get();
	};
	uam::AcpSessionState* root_session = start_session("usage-caller");
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	const auto issue = [&](uam::AcpSessionState& session, const std::string& chat_id)
	{
		nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
		UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, *ChatDomainService().FindChatById(app, chat_id), "session/new", setup, &error));
		// A read-only (Plan) session is still offered the tool.
		UAM_ASSERT(uam::UamControlService::HiddenToolsForTests(setup["params"]["mcpServers"].back()).find("usage_report") == std::string::npos);
		return session.uam_control_capability_id;
	};
	const std::string capability = issue(*root_session, "usage-caller");
	const auto call = [&](const std::string& id, const std::string& request_id)
	{
		return uam::UamControlService::HandleRequestForTests(app, id,
		    {{"requestId", request_id}, {"method", "usage_report"}, {"arguments", nlohmann::json::object()}}, 1000000);
	};

	// No allowance service: totals still come back and the allowance says why it is missing.
	nlohmann::json report = call(capability, "usage-1");
	UAM_ASSERT(report.value("ok", false));
	const nlohmann::json& totals = report["result"];
	UAM_ASSERT_EQ(totals["tokens"]["input"].get<std::int64_t>(), std::int64_t{4000});
	UAM_ASSERT_EQ(totals["tokens"]["output"].get<std::int64_t>(), std::int64_t{600});
	UAM_ASSERT_EQ(totals["tokens"]["total"].get<std::int64_t>(), std::int64_t{4600});
	UAM_ASSERT_EQ(totals["messagesWithUsage"].get<std::size_t>(), std::size_t{2});
	UAM_ASSERT(std::abs(totals["estimatedCostUsd"].get<double>() - 0.75) < 1e-9);
	UAM_ASSERT_EQ(totals.value("costBasis", ""), std::string("estimate"));
	UAM_ASSERT_EQ(totals["accountAllowance"].value("status", ""), std::string("unavailable"));
	UAM_ASSERT(!totals["accountAllowance"].value("reason", "").empty());
	// The call is audited like the other read-only tools, and changes nothing else.
	UAM_ASSERT_EQ(ChatDomainService().FindChatById(app, "usage-caller")->uam_control_audit.back().method, std::string("usage_report"));
	UAM_ASSERT_EQ(ChatDomainService().FindChatById(app, "usage-caller")->messages.size(), std::size_t{4});

	// The cached allowance of this chat's provider is reported as shares and resets; money figures stay out.
	uam::usage::AccountAllowanceFetchResult fetched;
	fetched.limits = {{"updatedAt", 1700000000000LL}, {"planType", "pro"},
	                  {"primary", {{"usedPercent", 40}, {"resetsAt", 1800000000LL}, {"windowDurationMinutes", 300}}},
	                  {"credits", {{"hasCredits", true}, {"unlimited", false}, {"balance", "$12.34"}}},
	                  {"individualLimit", {{"limit", "$100.00"}, {"used", "$60.00"}, {"remainingPercent", 40}, {"resetsAt", 1800000000LL}}}};
	fetched.windows = nlohmann::json::array({{{"id", "daily"}, {"label", "Daily requests"}, {"usedPercent", 10}}});
	fetched.primary_label = "5-hour";
	std::atomic<int> reads{0};
	auto allowances = std::make_shared<uam::usage::AccountAllowanceService>(temp.root,
	    std::vector<uam::usage::AccountAllowanceProviderConfig>{{"gemini-cli", {"gemini"}}, {"codex-cli", {"codex"}}},
	    [&](const uam::usage::AccountAllowanceProviderConfig&, const std::filesystem::path&, std::stop_token, bool) { ++reads; return fetched; });
	app.account_allowances = allowances;
	const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	// Both providers read once at start; wait for both, so a late read cannot be mistaken for one the tool started.
	while ((allowances->CachedRow("gemini-cli").value("status", "") != "ready" || allowances->CachedRow("codex-cli").value("status", "") != "ready") &&
	       std::chrono::steady_clock::now() < ready_deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	const int reads_before = reads.load();
	report = call(capability, "usage-2");
	UAM_ASSERT(report.value("ok", false));
	const nlohmann::json& allowance = report["result"]["accountAllowance"];
	UAM_ASSERT_EQ(allowance.value("status", ""), std::string("ready"));
	UAM_ASSERT_EQ(allowance.value("providerId", ""), std::string("gemini-cli"));
	UAM_ASSERT_EQ(allowance["primary"]["usedPercent"], nlohmann::json(40));
	UAM_ASSERT_EQ(allowance["primary"]["label"], nlohmann::json("5-hour"));
	UAM_ASSERT_EQ(allowance["windows"].size(), std::size_t{1});
	UAM_ASSERT_EQ(allowance["spendLimitRemainingPercent"], nlohmann::json(40));
	const std::string dumped = report.dump();
	for (const std::string hidden : {"$12.34", "$100.00", "$60.00", "codex-cli", "usage-other", "usage-child"})
		UAM_ASSERT(dumped.find(hidden) == std::string::npos);
	UAM_ASSERT_EQ(reads.load(), reads_before);

	// An SSH chat's account lives on its host, which UAM does not read.
	ChatDomainService().FindChatById(app, "usage-caller")->execution_host_id = "ssh-host";
	report = call(capability, "usage-3");
	UAM_ASSERT_EQ(report["result"]["accountAllowance"].value("status", ""), std::string("unavailable"));
	ChatDomainService().FindChatById(app, "usage-caller")->execution_host_id = "local";

	// A delegated child reports its own transcript, never its parent's.
	uam::AcpSessionState* child_session = start_session("usage-child");
	const std::string child_capability = issue(*child_session, "usage-child");
	report = call(child_capability, "usage-child-1");
	UAM_ASSERT(report.value("ok", false));
	UAM_ASSERT_EQ(report["result"]["tokens"]["total"].get<std::int64_t>(), std::int64_t{77000});

	// A transcript that is not loaded is not reported as zero.
	ChatDomainService().FindChatById(app, "usage-caller")->messages_loaded = false;
	report = call(capability, "usage-4");
	UAM_ASSERT(!report.value("ok", true));
	ChatDomainService().FindChatById(app, "usage-caller")->messages_loaded = true;
	uam::UamControlService::Shutdown(app);
}

namespace
{
	/// A read-only (Plan) structured session for one chat, with its UAM capability, for the background-read tools.
	struct ReadToolFixture
	{
		TempDir temp;
		uam::AppState app;
		std::string error;

		explicit ReadToolFixture(const std::string& name) : temp(name)
		{
			app.data_root = temp.root / "data";
			fs::create_directories(app.data_root);
		}

		~ReadToolFixture() { uam::UamControlService::Shutdown(app); }

		ChatSession& AddChat(const std::string& id, const fs::path& workspace)
		{
			ChatSession chat = ChatDomainService().CreateNewChat("", "gemini-cli");
			chat.id = id;
			chat.uam_control_enabled = true;
			chat.uam_agent_id = "plan";
			chat.execution_host_id = "local";
			chat.workspace_directory = uam::paths::Utf8PathString(workspace);
			app.chats.push_back(std::move(chat));
			return app.chats.back();
		}

		std::string Issue(const std::string& chat_id)
		{
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = chat_id;
			session->provider_id = "gemini-cli";
			session->running = true;
			session->active_uam_agent_id = "plan";
			session->active_uam_agent_workspace_access = "read";
			uam::AcpSessionState& raw = *session;
			app.acp_sessions.push_back(std::move(session));
			if (app.uam_control_manager_id.empty()) UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
			nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
			UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, raw, *ChatDomainService().FindChatById(app, chat_id), "session/new", setup, &error));
			return raw.uam_control_capability_id;
		}

		nlohmann::json Call(const std::string& capability, const std::string& request_id, const std::string& method, nlohmann::json arguments = nlohmann::json::object())
		{
			return uam::UamControlService::HandleRequestForTests(app, capability,
			    {{"requestId", request_id}, {"method", method}, {"arguments", std::move(arguments)}}, uam::time::SystemEpochMillisecondsNow());
		}

		/// Runs the ordinary poll until the read's reply file is written, then reads and removes it.
		nlohmann::json AwaitReply(const std::string& capability, const std::string& request_id)
		{
			const auto owner = std::ranges::find(app.uam_control_capabilities, capability, &uam::UamControlCapability::id);
			UAM_ASSERT(owner != app.uam_control_capabilities.end());
			const fs::path reply = owner->directory / "responses" / (request_id + ".json");
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
			while (!fs::exists(reply) && std::chrono::steady_clock::now() < deadline)
			{
				(void)uam::UamControlService::ProcessPendingRequests(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			std::string text;
			UAM_ASSERT(uam::io::TryReadTextFile(reply, text));
			fs::remove(reply);
			return nlohmann::json::parse(text);
		}
	};
}

UAM_TEST(UamControlWorktreeStatusReadsTheCallingChatsGitWorkspaceOffTheAppThread)
{
	if (!GitAvailableForTests())
	{
		std::fprintf(stderr, "SKIP worktree_status Git case: git is not installed\n");
		return;
	}
	ReadToolFixture fixture("uam-control-worktree-git");
	const fs::path repo = fixture.temp.root / "repo";
	const fs::path other_repo = fixture.temp.root / "other";
	for (const fs::path& path : {repo, other_repo})
	{
		fs::create_directories(path);
		UAM_ASSERT(RunGitForTest(path, "init -q"));
		UAM_ASSERT(RunGitForTest(path, "config user.email uam@example.invalid"));
		UAM_ASSERT(RunGitForTest(path, "config user.name UAM"));
		UAM_ASSERT(RunGitForTest(path, "checkout -q -b feature-status"));
		UAM_ASSERT(uam::io::WriteTextFile(path / "tracked.txt", "one\ntwo\n"));
		UAM_ASSERT(RunGitForTest(path, "add tracked.txt"));
		UAM_ASSERT(RunGitForTest(path, "commit -q -m initial"));
	}
	UAM_ASSERT(uam::io::WriteTextFile(repo / "tracked.txt", "one\ntwo\nprivate-content-marker\nfour\n"));
	UAM_ASSERT(uam::io::WriteTextFile(repo / "new.txt", "a\nb\nc\n"));
	UAM_ASSERT(uam::io::WriteTextFile(other_repo / "unrelated-change.txt", "x\n"));
	fixture.AddChat("worktree-caller", repo);
	fixture.AddChat("worktree-other", other_repo);
	const std::string capability = fixture.Issue("worktree-caller");

	// The read runs on a worker; the request itself only starts it, and the poll writes the audited reply.
	UAM_ASSERT(fixture.Call(capability, "status-1", "worktree_status").value("pendingBackgroundRead", false));
	// One read at a time per chat: a second request before the reply is refused at once.
	const nlohmann::json busy = fixture.Call(capability, "status-busy", "worktree_status");
	UAM_ASSERT(!busy.value("ok", true));
	UAM_ASSERT(busy.value("error", "").find("still running") != std::string::npos);
	const nlohmann::json reply = fixture.AwaitReply(capability, "status-1");
	UAM_ASSERT(reply.value("ok", false));
	const nlohmann::json& result = reply["result"];
	UAM_ASSERT_EQ(result.value("vcs", ""), std::string("git"));
	UAM_ASSERT_EQ(result.value("branch", ""), std::string("feature-status"));
	UAM_ASSERT(result.value("lineCountsComplete", false));
	UAM_ASSERT(!result.value("truncated", true));
	UAM_ASSERT_EQ(result["summary"]["files"].get<std::size_t>(), std::size_t{2});
	std::map<std::string, nlohmann::json> files;
	for (const nlohmann::json& file : result["changedFiles"]) files[file.value("path", "")] = file;
	UAM_ASSERT(files.contains("tracked.txt") && files.contains("new.txt"));
	UAM_ASSERT_EQ(files["tracked.txt"]["additions"].get<int>(), 2);
	UAM_ASSERT_EQ(files["new.txt"]["additions"].get<int>(), 3);
	UAM_ASSERT_EQ(result["summary"]["additions"].get<std::int64_t>(), std::int64_t{5});
	// Paths and counts only: file contents, the absolute workspace and another chat's changes never appear.
	const std::string dumped = reply.dump();
	for (const std::string& hidden : {std::string("private-content-marker"), std::string("unrelated-change"), uam::paths::Utf8PathString(fixture.temp.root)})
		UAM_ASSERT(dumped.find(hidden) == std::string::npos);
	UAM_ASSERT_EQ(ChatDomainService().FindChatById(fixture.app, "worktree-caller")->uam_control_audit.back().method, std::string("worktree_status"));

	// A chat moved to another workspace while its read ran is answered with an error, not the old workspace.
	UAM_ASSERT(fixture.Call(capability, "status-moved", "worktree_status").value("pendingBackgroundRead", false));
	ChatDomainService().FindChatById(fixture.app, "worktree-caller")->workspace_directory = uam::paths::Utf8PathString(other_repo);
	const nlohmann::json moved = fixture.AwaitReply(capability, "status-moved");
	UAM_ASSERT(!moved.value("ok", true));
	UAM_ASSERT(moved.value("error", "").find("changed") != std::string::npos);
	ChatDomainService().FindChatById(fixture.app, "worktree-caller")->workspace_directory = uam::paths::Utf8PathString(repo);

	// A cancelled read writes no reply. Its slot stays taken until the read really ends, so cancelling and
	// retrying cannot pile up git processes.
	const fs::path responses = std::ranges::find(fixture.app.uam_control_capabilities, capability, &uam::UamControlCapability::id)->directory / "responses";
	UAM_ASSERT(fixture.Call(capability, "status-connect", "_mcp_initialized", {{"connectionId", "connection-a"}}).value("ok", false));
	UAM_ASSERT(fixture.Call(capability, "status-cancelled", "worktree_status").value("pendingBackgroundRead", false));
	UAM_ASSERT(fixture.Call(capability, "status-cancel", "_mcp_cancel_request", {{"connectionId", "connection-a"}, {"requestId", "status-cancelled"}}).value("ok", false));
	UAM_ASSERT(!fixture.Call(capability, "status-during-cancel", "worktree_status").value("ok", true));
	const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (!fixture.app.uam_control_background_reads.empty() && std::chrono::steady_clock::now() < drain_deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(fixture.app.uam_control_background_reads.empty());
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(!fs::exists(responses / "status-cancelled.json"));
	UAM_ASSERT(fixture.Call(capability, "status-after-cancel", "worktree_status").value("pendingBackgroundRead", false));
	UAM_ASSERT(fixture.AwaitReply(capability, "status-after-cancel").value("ok", false));

	// A long change list stays under the 64 KiB transport with an explicit marker, and skips line counts.
	for (int index = 0; index < 1500; ++index)
		UAM_ASSERT(uam::io::WriteTextFile(repo / ("generated-file-with-a-deliberately-long-name-for-the-budget-" + std::to_string(index) + ".txt"), "x\n"));
	UAM_ASSERT(fixture.Call(capability, "status-large", "worktree_status").value("pendingBackgroundRead", false));
	const nlohmann::json large = fixture.AwaitReply(capability, "status-large");
	UAM_ASSERT(large.value("ok", false));
	UAM_ASSERT(large["result"].value("truncated", false));
	UAM_ASSERT_EQ(large["result"]["summary"]["files"].get<std::size_t>(), std::size_t{1502});
	UAM_ASSERT_EQ(large["result"]["changedFiles"].size() + large["result"]["omittedFiles"].get<std::size_t>(), std::size_t{1502});
	UAM_ASSERT(!large["result"].value("lineCountsComplete", true));
	UAM_ASSERT(large["result"]["summary"]["additions"].is_null());
	UAM_ASSERT(nlohmann::json(large.dump()).dump().size() + 256 <= 64U * 1024U);

	// Not a repository: an ordinary answer that says so.
	fixture.AddChat("worktree-plain", fixture.temp.root / "plain");
	fs::create_directories(fixture.temp.root / "plain");
	const std::string plain_capability = fixture.Issue("worktree-plain");
	UAM_ASSERT(fixture.Call(plain_capability, "status-plain", "worktree_status").value("pendingBackgroundRead", false));
	const nlohmann::json plain = fixture.AwaitReply(plain_capability, "status-plain");
	UAM_ASSERT(plain.value("ok", false));
	UAM_ASSERT(!plain["result"].value("available", true));
}

#ifndef _WIN32
UAM_TEST(UamControlWorktreeStatusReadsAnSvnWorkingCopy)
{
	if (!RunTestCommand("svn --version --quiet") || !RunTestCommand("svnadmin --version --quiet"))
	{
		std::fprintf(stderr, "SKIP worktree_status SVN case: svn or svnadmin is not installed\n");
		return;
	}
	ReadToolFixture fixture("uam-control-worktree-svn");
	const fs::path repository = fixture.temp.root / "repository";
	const fs::path checkout = fixture.temp.root / "checkout";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	const auto svn = [&](const fs::path& cwd, std::vector<std::string> args)
	{
		args.insert(args.begin() + 1, "--non-interactive");
		const ProcessExecutionResult result = uam::RunSvn(cwd, args);
		return result.ok && result.exit_code == 0;
	};
	UAM_ASSERT(svn(fixture.temp.root, {"checkout", "file://" + uam::paths::Utf8PathString(repository), "checkout"}));
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "tracked.txt", "one\n"));
	UAM_ASSERT(svn(checkout, {"add", "tracked.txt"}));
	UAM_ASSERT(svn(checkout, {"commit", "-m", "initial"}));
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "tracked.txt", "one\ntwo\n"));
	fixture.AddChat("worktree-svn", checkout);
	const std::string capability = fixture.Issue("worktree-svn");
	UAM_ASSERT(fixture.Call(capability, "status-svn", "worktree_status").value("pendingBackgroundRead", false));
	const nlohmann::json reply = fixture.AwaitReply(capability, "status-svn");
	UAM_ASSERT(reply.value("ok", false));
	UAM_ASSERT_EQ(reply["result"].value("vcs", ""), std::string("svn"));
	UAM_ASSERT(reply["result"].contains("revision"));
	UAM_ASSERT_EQ(reply["result"]["changedFiles"].size(), std::size_t{1});
	UAM_ASSERT_EQ(reply["result"]["changedFiles"][0].value("path", ""), std::string("tracked.txt"));
}
#endif

UAM_TEST(UamControlMemorySearchUsesOnlyTheCallingChatsRecallScopes)
{
	ReadToolFixture fixture("uam-control-memory-search");
	const fs::path workspace = fixture.temp.root / "workspace";
	const fs::path other_workspace = fixture.temp.root / "other-workspace";
	fs::create_directories(workspace);
	fs::create_directories(other_workspace);
	const std::string category = uam::memory::SupportedCategories().front();
	const auto remember = [&](const fs::path& root, const std::string& name, const std::string& fact)
	{
		const fs::path directory = MemoryService::CategoryPath(root, category);
		fs::create_directories(directory);
		UAM_ASSERT(uam::io::WriteTextFile(directory / (name + ".md"), "# " + name + "\n\n## Memory\n" + fact + "\n"));
	};
	remember(MemoryService::GlobalMemoryRoot(fixture.app.data_root), "global-widget", "Widget builds use tabs for indentation.");
	remember(MemoryService::LocalMemoryRoot(workspace), "workspace-widget", "The widget workspace keeps release notes in docs.");
	remember(MemoryService::LocalMemoryRoot(other_workspace), "other-widget", "Another widget indentation release note-marker-other-workspace.");
	fixture.AddChat("memory-caller", workspace);
	fixture.AddChat("memory-other", other_workspace);
	const std::string capability = fixture.Issue("memory-caller");
	const auto search = [&](const std::string& request_id, const std::string& query)
	{
		const nlohmann::json started = fixture.Call(capability, request_id, "memory_search", {{"query", query}});
		return started.value("pendingBackgroundRead", false) ? fixture.AwaitReply(capability, request_id) : started;
	};

	// Global and this chat's workspace memories match; another workspace's never does.
	nlohmann::json reply = search("memory-1", "widget indentation release");
	UAM_ASSERT(reply.value("ok", false));
	const nlohmann::json& results = reply["result"]["results"];
	UAM_ASSERT_EQ(results.size(), std::size_t{2});
	std::set<std::string> scopes;
	for (const nlohmann::json& result : results) scopes.insert(result.value("scope", ""));
	UAM_ASSERT(scopes == std::set<std::string>({"global", "workspace"}));
	UAM_ASSERT(reply.dump().find("note-marker-other-workspace") == std::string::npos);
	// The order is recall's own ranking for the same chat and words.
	const ChatSession& caller = *ChatDomainService().FindChatById(fixture.app, "memory-caller");
	const std::vector<MemoryService::RecallMatch> ranked = MemoryService::RankRecall(MemoryService::RecallRoots(fixture.app, caller), "widget indentation release");
	UAM_ASSERT_EQ(ranked.size(), std::size_t{2});
	UAM_ASSERT_EQ("- " + results[0].value("text", ""), ranked[0].text);
	UAM_ASSERT_EQ(ChatDomainService().FindChatById(fixture.app, "memory-caller")->uam_control_audit.back().method, std::string("memory_search"));

	// A query without searchable words answers at once with no results.
	reply = fixture.Call(capability, "memory-empty", "memory_search", {{"query", "the and to"}});
	UAM_ASSERT(reply.value("ok", false));
	UAM_ASSERT(reply["result"]["results"].empty());

	// Many matches: at most ten, with an explicit marker for the rest.
	for (int index = 0; index < 25; ++index)
		remember(MemoryService::GlobalMemoryRoot(fixture.app.data_root), "bulk-" + std::to_string(index), "Bulk widget fact number " + std::to_string(index) + ".");
	reply = search("memory-many", "widget");
	UAM_ASSERT(reply.value("ok", false));
	UAM_ASSERT_EQ(reply["result"]["results"].size(), std::size_t{10});
	UAM_ASSERT_EQ(reply["result"]["matches"].get<std::size_t>(), std::size_t{27});
	UAM_ASSERT(reply["result"].value("truncated", false));
	UAM_ASSERT_EQ(reply["result"]["omittedMatches"].get<std::size_t>(), std::size_t{17});
	UAM_ASSERT(nlohmann::json(reply.dump()).dump().size() + 256 <= 64U * 1024U);

	// Where recall reads nothing, search refuses: memory off for the chat, or a chat on an SSH host.
	ChatDomainService().FindChatById(fixture.app, "memory-caller")->memory_level = "off";
	reply = fixture.Call(capability, "memory-off", "memory_search", {{"query", "widget"}});
	UAM_ASSERT(!reply.value("ok", true));
	UAM_ASSERT(reply.value("error", "").find("turned off") != std::string::npos);
	ChatDomainService().FindChatById(fixture.app, "memory-caller")->memory_level = "strict";
	ChatDomainService().FindChatById(fixture.app, "memory-caller")->execution_host_id = "ssh-host";
	reply = fixture.Call(capability, "memory-ssh", "memory_search", {{"query", "widget"}});
	UAM_ASSERT(!reply.value("ok", true));
	ChatDomainService().FindChatById(fixture.app, "memory-caller")->execution_host_id = "local";

	// Arguments are a single bounded, non-blank query.
	const std::vector<nlohmann::json> invalid = {nlohmann::json::object(), nlohmann::json{{"query", "   "}}, nlohmann::json{{"query", std::string(513, 'w')}},
	                                             nlohmann::json{{"query", "widget"}, {"scope", "all"}}, nlohmann::json{{"query", 1}}};
	for (std::size_t index = 0; index < invalid.size(); ++index)
	{
		const nlohmann::json refused = fixture.Call(capability, "memory-bad-" + std::to_string(index), "memory_search", invalid[index]);
		UAM_ASSERT(!refused.value("ok", true) && refused.value("error", "").find("invalid arguments") != std::string::npos);
	}
}

UAM_TEST(UamControlUserQuestionRoutesThroughTheExistingGuiInput)
{
	TempDir temp("uam-control-user-question");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession root = ChatDomainService().CreateNewChat("", "opencode-cli");
	root.id = "chat-user-question-root";
	root.uam_control_enabled = true;
	root.execution_host_id = "local";
	const std::string root_id = root.id;
	app.chats.push_back(std::move(root));
	auto root_session = std::make_unique<uam::AcpSessionState>();
	root_session->chat_id = root_id;
	root_session->provider_id = "opencode-cli";
	root_session->running = true;
	uam::AcpSessionState* raw_root_session = root_session.get();
	app.acp_sessions.push_back(std::move(root_session));
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	nlohmann::json tools = uam::UamControlService::ToolDefinitionsForTests();
	const auto question_tool = std::ranges::find(tools, "user_question", [](const nlohmann::json& tool) {
		return tool.value("name", "");
	});
	UAM_ASSERT(question_tool != tools.end());
	UAM_ASSERT((*question_tool)["inputSchema"]["required"] == nlohmann::json::array({"question"}));

	nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(
	    app, *raw_root_session, app.chats.front(), "session/new", setup, &error));
	const std::string capability_id = app.uam_control_capabilities.front().id;
	const std::filesystem::path root_directory = app.uam_control_capabilities.front().directory;
	const int64_t now = uam::time::SystemEpochMillisecondsNow();
	UAM_ASSERT_EQ(uam::UamControlService::HandleRequestForTests(
	    app, capability_id, {{"requestId", "invalid-question"}, {"method", "user_question"},
	                         {"arguments", {{"question", "Which browser?"}, {"unexpected", "value"}}}}, now)
	                  .value("error", ""),
	              std::string("Control request has an unknown method or invalid arguments."));
	const nlohmann::json request = {
	    {"requestId", "question-root"}, {"method", "user_question"},
	    {"arguments", {{"question", "Which browser should I use?"}, {"options", {"Firefox", "Safari"}}}},
	};
	UAM_ASSERT(uam::UamControlService::HandleRequestForTests(app, capability_id, request, now)
	               .value("pendingApproval", false));
	UAM_ASSERT(!app.chats.front().interaction_at.empty());
	const auto pending = uam::UamControlService::PendingApprovalForChat(app, root_id);
	UAM_ASSERT(pending.has_value());
	UAM_ASSERT_EQ(pending->questions.front().id, std::string("userQuestion"));
	UAM_ASSERT_EQ(pending->questions.front().question, std::string("Which browser should I use?"));
	UAM_ASSERT_EQ(pending->questions.front().options.size(), static_cast<std::size_t>(2));
	UAM_ASSERT(pending->questions.front().is_other);
	const nlohmann::json serialized = uam::StateSerializer::Serialize(app, true);
	UAM_ASSERT_EQ(serialized["chats"][0]["acpSession"]["pendingUserInput"]["questions"][0]["id"],
	              std::string("userQuestion"));
	UAM_ASSERT(uam::UamControlService::ResolveApproval(
	    app, root_id, pending->request_id_json,
	    {{"userQuestion", {"Brave"}}}, &error));
	std::string response_text;
	UAM_ASSERT(uam::io::TryReadTextFile(root_directory / "responses" / "question-root.json", response_text));
	UAM_ASSERT_EQ(nlohmann::json::parse(response_text)["result"]["answer"], std::string("Brave"));

	ChatSession child = ChatDomainService().CreateNewChat("", "opencode-cli");
	child.id = "chat-user-question-child";
	child.uam_control_enabled = true;
	child.execution_host_id = "local";
	child.agent_run_id = "question-child-run";
	const std::string child_id = child.id;
	app.chats.push_back(std::move(child));
	AgentRun child_run;
	child_run.id = "question-child-run";
	child_run.root_chat_id = root_id;
	child_run.transcript_chat_id = child_id;
	child_run.status = "running";
	app.agent_runs.push_back(std::move(child_run));
	auto child_session = std::make_unique<uam::AcpSessionState>();
	child_session->chat_id = child_id;
	child_session->provider_id = "opencode-cli";
	child_session->running = true;
	uam::AcpSessionState* raw_child_session = child_session.get();
	app.acp_sessions.push_back(std::move(child_session));
	setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(
	    app, *raw_child_session, app.chats.back(), "session/new", setup, &error));
	const std::string child_capability_id = app.uam_control_capabilities.back().id;
	const nlohmann::json child_request = {
	    {"requestId", "question-child"}, {"method", "user_question"},
	    {"arguments", {{"question", "What should I inspect next?"}}},
	};
	UAM_ASSERT(uam::UamControlService::HandleRequestForTests(
	    app, child_capability_id, child_request, now).value("pendingApproval", false));
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	const auto child_pending = uam::UamControlService::PendingApprovalForChat(app, child_id);
	UAM_ASSERT(child_pending.has_value());
	// The child's own chat is never listed, so its root chat asks, and the answer finds the child again.
	const nlohmann::json asked_in_root = uam::StateSerializer::Serialize(app, true)["chats"][0]["acpSession"];
	UAM_ASSERT_EQ(asked_in_root["pendingUserInput"]["requestId"], nlohmann::json("subagent:" + child_id + ":" + child_pending->request_id_json));
	UAM_ASSERT_EQ(asked_in_root["pendingUserInput"]["questions"][0]["question"], nlohmann::json("What should I inspect next?"));
	UAM_ASSERT_EQ(asked_in_root["attentionKind"], nlohmann::json("question"));
	std::string owner = root_id, owned_request = asked_in_root["pendingUserInput"]["requestId"];
	UAM_ASSERT(uam::ManagedSubagentControlService::ResolveRequestOwner(app, owner, owned_request));
	UAM_ASSERT(owner == child_id && owned_request == child_pending->request_id_json);
	UAM_ASSERT_EQ(uam::ManagedSubagentControlService::WaitingFor(app, app.agent_runs.back()), std::string_view("answer"));
	const nlohmann::json concurrent_root_request = {
	    {"requestId", "question-concurrent-root"}, {"method", "user_question"},
	    {"arguments", {{"question", "Can the root chat proceed?"}}},
	};
	UAM_ASSERT(uam::UamControlService::HandleRequestForTests(
	    app, capability_id, concurrent_root_request, now).value("pendingApproval", false));
	const auto concurrent_root_pending = uam::UamControlService::PendingApprovalForChat(app, root_id);
	UAM_ASSERT(concurrent_root_pending.has_value());
	UAM_ASSERT(uam::UamControlService::ResolveApproval(
	    app, root_id, concurrent_root_pending->request_id_json,
	    {{"userQuestion", {"Yes"}}}, &error));
	UAM_ASSERT(uam::UamControlService::PendingApprovalForChat(app, child_id).has_value());
	UAM_ASSERT(uam::UamControlService::ResolveApproval(
	    app, child_id, child_pending->request_id_json,
	    {{"userQuestion", {"Review the SSH runtime"}}}, &error));
	UAM_ASSERT(uam::ManagedSubagentControlService::WaitingRequests(app).empty());
	UAM_ASSERT(uam::ManagedSubagentControlService::WaitingFor(app, app.agent_runs.back()).empty());

	// A question has no deadline. Only its caller leaving ends it: the provider cancelling the call, or its tool
	// connection closing or being replaced.
	const auto ask = [&](const char* id)
	{
		UAM_ASSERT(uam::UamControlService::HandleRequestForTests(app, capability_id,
		    {{"requestId", id}, {"method", "user_question"}, {"arguments", {{"question", "This waits for the user."}}}}, now).value("pendingApproval", false));
		(void)uam::UamControlService::ProcessPendingRequests(app);
		UAM_ASSERT(uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	};
	const auto transport = [&](const char* id, const char* method, nlohmann::json arguments)
	{
		return uam::UamControlService::HandleRequestForTests(app, capability_id, {{"requestId", id}, {"method", method}, {"arguments", std::move(arguments)}}, now).value("ok", false);
	};
	UAM_ASSERT(transport("question-connect", "_mcp_initialized", {{"connectionId", "connection-a"}}));
	ask("question-cancelled");
	UAM_ASSERT(transport("question-cancel-other", "_mcp_cancel_request", {{"connectionId", "connection-a"}, {"requestId", "another-call"}}));
	UAM_ASSERT(uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	UAM_ASSERT(transport("question-cancel", "_mcp_cancel_request", {{"connectionId", "connection-a"}, {"requestId", "question-cancelled"}}));
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	ask("question-replaced");
	UAM_ASSERT(transport("question-reconnect", "_mcp_initialized", {{"connectionId", "connection-b"}}));
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	ask("question-closed");
	UAM_ASSERT(transport("question-disconnect", "_mcp_disconnected", {{"connectionId", "connection-b"}}));
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());

	// A caller that gave up without cancelling is gone once its turn ends, however it ends (#898).
	const auto ended_with_error = [&](const char* id)
	{
		std::string text;
		UAM_ASSERT(uam::io::TryReadTextFile(root_directory / "responses" / (std::string(id) + ".json"), text));
		const nlohmann::json reply = nlohmann::json::parse(text);
		UAM_ASSERT(!reply.value("ok", true));
		UAM_ASSERT(reply.value("error", "").find("turn that made this request ended") != std::string::npos);
	};
	UAM_ASSERT(transport("question-reconnect-turn", "_mcp_initialized", {{"connectionId", "connection-c"}}));
	raw_root_session->processing = true;
	raw_root_session->turn_serial = 4;
	ask("question-turn-ended");
	raw_root_session->reconnect_pending = true; // A remote turn being reattached is the same turn.
	raw_root_session->processing = false;
	(void)uam::UamControlService::ProcessPendingRequests(app);
	UAM_ASSERT(uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	raw_root_session->reconnect_pending = false;
	raw_root_session->recovering_remote_turn = true;
	(void)uam::UamControlService::ProcessPendingRequests(app);
	UAM_ASSERT(uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	raw_root_session->recovering_remote_turn = false;
	raw_root_session->claude_live_background_task_ids.insert("task-1"); // A background agent may still be waiting.
	(void)uam::UamControlService::ProcessPendingRequests(app);
	UAM_ASSERT(uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	raw_root_session->claude_live_background_task_ids.clear();
	(void)uam::UamControlService::ProcessPendingRequests(app);
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	ended_with_error("question-turn-ended");
	raw_root_session->processing = true;
	ask("question-next-turn");
	raw_root_session->turn_serial = 5;
	(void)uam::UamControlService::ProcessPendingRequests(app);
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, root_id).has_value());
	ended_with_error("question-next-turn");

	uam::UamControlService::Shutdown(app);
}

UAM_TEST(CodexTurnCancelDeclinesPendingUamQuestion)
{
	struct Case { const char* method; nlohmann::json arguments; const char* question_id; std::string answer; bool timeout; bool loop = false; };
	const std::vector<Case> cases = {
	    {"user_question", {{"question", "Which branch?"}, {"options", {"main", "dev"}}}, "userQuestion", "main", false},
	    {"computer_use_request", {{"reason", "The task needs a visible browser."}}, "computerUse", "Allow", false},
	    {"goal_create", {{"objective", "Finish the bounded task."}, {"idempotencyKey", "cancel-goal"}}, "goalCreate", "Allow", false},
	    {"user_question", {{"question", "Which branch?"}}, "userQuestion", "main", true},
	    {"user_question", {{"question", "Which branch?"}}, "userQuestion", "main", false, true},
	};
	for (const Case& test_case : cases)
	{
		TempDir temp("uam-control-codex-question-cancel");
		uam::AppState app;
		app.data_root = temp.root;
		auto add_chat = [&](const std::string& id, const std::string& provider) -> uam::AcpSessionState& {
			ChatSession chat = ChatDomainService().CreateNewChat("", provider);
			chat.id = id;
			chat.uam_control_enabled = true;
			chat.execution_host_id = "local";
			chat.messages.push_back(Message{MessageRole::User, "Open Safari for my task."});
			chat.messages.back().created_at = "owned-user-turn";
			app.chats.push_back(std::move(chat));
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = id;
			session->provider_id = provider;
			session->running = session->processing = true;
			session->turn_serial = 1;
			session->turn_first_user_message_index = session->turn_user_message_index = 0;
			app.acp_sessions.push_back(std::move(session));
			return *app.acp_sessions.back();
		};
		uam::AcpSessionState& codex = add_chat("chat-codex-question-cancel", "codex-cli");
		codex.protocol_kind = uam::provider_profile_constants::kProtocolCodexAppServer;
		codex.codex_thread_id = codex.session_id = "thread";
		codex.codex_turn_id = "turn";
		codex.session_ready = true;
		uam::AcpSessionState& other = add_chat("chat-other-question", "opencode-cli");
		ManualCompactionWriter transport(codex);
		std::string error;
		UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
		auto issue = [&](uam::AcpSessionState& session, std::size_t chat_index) {
			nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
			UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, app.chats[chat_index], "session/new", setup, &error));
			return app.uam_control_capabilities.back();
		};
		const uam::UamControlCapability codex_capability = issue(codex, 0);
		const uam::UamControlCapability other_capability = issue(other, 1);
		const int64_t now = uam::time::SystemEpochMillisecondsNow();
		UAM_ASSERT(uam::UamControlService::HandleRequestForTests(app, codex_capability.id,
		    {{"requestId", "codex-request"}, {"method", test_case.method}, {"arguments", test_case.arguments}}, now)
		               .value("pendingApproval", false));
		UAM_ASSERT(uam::UamControlService::HandleRequestForTests(app, other_capability.id,
		    {{"requestId", "other-request"}, {"method", "user_question"}, {"arguments", {{"question", "Still needed?"}}}}, now)
		               .value("pendingApproval", false));
		const auto pending = uam::UamControlService::PendingApprovalForChat(app, codex.chat_id);
		UAM_ASSERT(pending.has_value());
		UAM_ASSERT_EQ(pending->questions.front().id, std::string(test_case.question_id));

		// A stop abandons the provider's tool call; its request must not stay answerable afterwards.
		if (test_case.loop)
		{
			codex.turn_started_time_s = codex.last_runtime_activity_time_s = 1.0;
			for (int i = 0; i < app.settings.stream_loop_repeat_limit; ++i) codex.stream_watch.ObserveTool("Read src/app.cpp", R"({"path":"src/app.cpp"})", "same contents", 0.1, 1.0 + i * 0.001);
			UAM_ASSERT(uam::HandleAcpTurnInactivityTimeout(app, codex, app.chats.front(), 2.0));
		}
		else if (test_case.timeout)
		{
			app.settings.active_turn_inactivity_timeout_seconds = 1;
			codex.turn_started_time_s = codex.last_runtime_activity_time_s = 1.0;
			UAM_ASSERT(uam::HandleAcpTurnInactivityTimeout(app, codex, app.chats.front(), 600.0));
		}
		else UAM_ASSERT(uam::CancelAcpTurn(app, codex.chat_id, &error));
		UAM_ASSERT(codex.stdin_writer->Flush(std::chrono::seconds(1)));
		UAM_ASSERT(transport.captured.find("turn/interrupt") != std::string::npos);
		UAM_ASSERT(std::ranges::find(app.uam_control_capabilities, codex_capability.id, &uam::UamControlCapability::id) !=
		           app.uam_control_capabilities.end()); // The capability survives; only the request is declined.
		UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, codex.chat_id).has_value());
		std::string response_text;
		UAM_ASSERT(uam::io::TryReadTextFile(codex_capability.directory / "responses" / "codex-request.json", response_text));
		const nlohmann::json response = nlohmann::json::parse(response_text);
		UAM_ASSERT(!response.value("ok", true));
		UAM_ASSERT_EQ(response.value("error", ""), test_case.loop ? "The turn stopped after the same tool call repeated " + std::to_string(app.settings.stream_loop_repeat_limit) + " times before this request was answered." : std::string(test_case.timeout ? uam::kAcpTimeoutDeclineReason : uam::kAcpUserStopDeclineReason));
		UAM_ASSERT(!uam::UamControlService::ResolveApproval(app, codex.chat_id, pending->request_id_json,
		                                                    {{test_case.question_id, {test_case.answer}}}, &error));
		UAM_ASSERT_EQ(app.chats.front().uam_control_audit.back().result, std::string("rejected"));
		UAM_ASSERT_EQ(app.chats.front().uam_control_audit.back().method, std::string(test_case.method));
		UAM_ASSERT(!app.chats.front().computer_use_enabled);
		UAM_ASSERT(uam::GoalService::FindActiveGoal(app, codex.chat_id) == nullptr);
		// Another session's pending request is untouched.
		UAM_ASSERT(uam::UamControlService::PendingApprovalForChat(app, other.chat_id).has_value());
		UAM_ASSERT(!std::filesystem::exists(other_capability.directory / "responses" / "other-request.json"));

		transport.Detach();
		uam::UamControlService::Shutdown(app);
	}
}

UAM_TEST(CefEditShortcutsReachFocusedFrameCommands)
{
	struct EditTargetProbe
	{
		int command = 0;
		void SelectAll() { command = MENU_ID_SELECT_ALL; }
		void Copy() { command = MENU_ID_COPY; }
		void Paste() { command = MENU_ID_PASTE; }
		void Cut() { command = MENU_ID_CUT; }
	};

	CefKeyEvent event{};
	event.type = KEYEVENT_RAWKEYDOWN;
	EditTargetProbe target;
	const auto assert_dispatch = [&](int key, int expected)
	{
		event.windows_key_code = key;
		target.command = 0;
		UAM_ASSERT(uam::cef::DispatchEditCommandForKeyEvent(event, target));
		UAM_ASSERT_EQ(target.command, expected);
	};

	for (const uint32_t modifier : {static_cast<uint32_t>(EVENTFLAG_CONTROL_DOWN), static_cast<uint32_t>(EVENTFLAG_COMMAND_DOWN)})
	{
		event.modifiers = modifier;
		assert_dispatch('A', MENU_ID_SELECT_ALL);
		assert_dispatch('C', MENU_ID_COPY);
		assert_dispatch('V', MENU_ID_PASTE);
		assert_dispatch('X', MENU_ID_CUT);
	}

	event.windows_key_code = 'A';
	event.modifiers = EVENTFLAG_COMMAND_DOWN | EVENTFLAG_ALT_DOWN;
	UAM_ASSERT(!uam::cef::DispatchEditCommandForKeyEvent(event, target));
	event.modifiers = EVENTFLAG_COMMAND_DOWN;
	event.type = KEYEVENT_KEYUP;
	UAM_ASSERT(!uam::cef::DispatchEditCommandForKeyEvent(event, target));
}

UAM_TEST(AgentDefinitionsAreProviderNeutralBoundedAndWorkspaceOverridable)
{
	TempDir temp("uam-agent-definitions");
	const fs::path workspace = temp.root / "workspace";
	const fs::path global_root = temp.root / "agents";
	const fs::path workspace_root = workspace / ".uam" / "agents";
	fs::create_directories(global_root);
	fs::create_directories(workspace_root);
	UAM_ASSERT(uam::io::WriteTextFile(
	    global_root / "reviewer.md",
	    "---\nversion: 1\nname: reviewer\ndescription: Global reviewer\nmode: both\nworkspaceAccess: read\nskills: [tests]\ndelegates: []\n---\nReview the work.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(
	    workspace_root / "reviewer.md",
	    "---\nversion: 1\nname: reviewer\ndescription: Workspace reviewer\nmode: primary\nworkspaceAccess: write\nskills: []\ndelegates: []\n---\nReview this workspace.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(
	    global_root / "provider-owned.md",
	    "---\nversion: 1\nname: provider-owned\ndescription: Invalid\nmode: primary\nworkspaceAccess: read\nprovider: opencode\nskills: []\ndelegates: []\n---\nDo not load.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(
	    global_root / "blocked.md",
	    "---\nversion: 1\nname: blocked\ndescription: Global fallback must not run\nmode: primary\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\nGlobal instructions.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(
	    workspace_root / "blocked.md",
	    "---\nversion: 1\nname: blocked\ndescription: Broken workspace override\nmode: primary\nworkspaceAccess: read\nprovider: opencode\nskills: []\ndelegates: []\n---\nBroken instructions.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(
	    global_root / "cycle-a.md",
	    "---\nversion: 1\nname: cycle-a\ndescription: Cycle A\nmode: subagent\nworkspaceAccess: read\nskills: []\ndelegates: [cycle-b]\n---\nA.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(
	    global_root / "cycle-b.md",
	    "---\nversion: 1\nname: cycle-b\ndescription: Cycle B\nmode: subagent\nworkspaceAccess: read\nskills: []\ndelegates: [cycle-a]\n---\nB.\n"));

	const uam::AgentDefinitionCatalog catalog = uam::AgentDefinitionService::Load(temp.root, workspace);
	const auto find = [&](std::string_view id) {
		return std::ranges::find(catalog.definitions, id, &uam::AgentDefinition::id);
	};
	UAM_ASSERT(find("build") != catalog.definitions.end());
	UAM_ASSERT(find("plan") != catalog.definitions.end());
	const auto reviewer = find("reviewer");
	UAM_ASSERT(reviewer != catalog.definitions.end());
	UAM_ASSERT(reviewer->workspace_override);
	UAM_ASSERT_EQ(reviewer->description, std::string("Workspace reviewer"));
	UAM_ASSERT(!reviewer->definition_hash.empty());
	UAM_ASSERT(reviewer->markdown_snapshot.find("Review this workspace") != std::string::npos);
	UAM_ASSERT(find("provider-owned") == catalog.definitions.end());
	UAM_ASSERT(find("blocked") == catalog.definitions.end());
	UAM_ASSERT(find("cycle-a") == catalog.definitions.end());
	UAM_ASSERT(find("cycle-b") == catalog.definitions.end());
	UAM_ASSERT(catalog.errors.size() >= static_cast<std::size_t>(2));
}

UAM_TEST(AgentDefinitionDiscoveryBoundsAggregateReadsAndVisibleDiagnostics)
{
	TempDir aggregate_temp("uam-agent-definition-aggregate-cap");
	const fs::path aggregate_root = aggregate_temp.root / "agents";
	fs::create_directories(aggregate_root);
	const std::string instructions(190U * 1024U, 'x');
	for (int index = 0; index < 48; ++index)
	{
		const std::string id = "agent-" + std::to_string(index);
		UAM_ASSERT(uam::io::WriteTextFile(
		    aggregate_root / (id + ".md"),
		    "---\nversion: 1\nname: " + id + "\ndescription: Bounded agent\nmode: primary\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\n" + instructions));
	}
	const uam::AgentDefinitionCatalog aggregate_catalog = uam::AgentDefinitionService::Load(aggregate_temp.root, {});
	UAM_ASSERT(aggregate_catalog.definitions.size() < static_cast<std::size_t>(50));
	UAM_ASSERT(std::ranges::any_of(aggregate_catalog.errors, [](const std::string& error) {
		return error.find("8 MiB scan limit") != std::string::npos;
	}));

	TempDir diagnostic_temp("uam-agent-definition-diagnostic-cap");
	const fs::path diagnostic_root = diagnostic_temp.root / "agents";
	fs::create_directories(diagnostic_root);
	for (int index = 0; index < 100; ++index)
	{
		UAM_ASSERT(uam::io::WriteTextFile(diagnostic_root / ("broken-" + std::to_string(index) + ".md"), "not frontmatter"));
	}
	const uam::AgentDefinitionCatalog diagnostic_catalog = uam::AgentDefinitionService::Load(diagnostic_temp.root, {});
	UAM_ASSERT(diagnostic_catalog.errors.size() <= static_cast<std::size_t>(64));
	UAM_ASSERT(diagnostic_catalog.errors.back().find("additional agent definition diagnostics omitted") != std::string::npos);
}

UAM_TEST(GlobalAgentEditorSavesValidDefinitionsAndRejectsInvalidOnes)
{
	TempDir temp("uam-agent-editor");
	uam::AgentDefinition agent{.id = "reviewer", .description = "Reviews diffs", .mode = "primary", .workspace_access = "read", .skills = {"tests"}, .instructions = "Review the work."};
	std::string error;
	UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(temp.root, agent, &error));
	const auto catalog = uam::AgentDefinitionService::Load(temp.root, {});
	const auto saved = std::ranges::find(catalog.definitions, std::string("reviewer"), &uam::AgentDefinition::id);
	UAM_ASSERT(saved != catalog.definitions.end() && saved->skills == std::vector<std::string>{"tests"} && saved->instructions == "Review the work.");
	agent.instructions = "";
	UAM_ASSERT(!uam::AgentDefinitionService::SaveGlobalAgent(temp.root, agent, &error));
	UAM_ASSERT(uam::AgentDefinitionService::Load(temp.root, {}).errors.empty());
	agent.id = "build";
	UAM_ASSERT(!uam::AgentDefinitionService::SaveGlobalAgent(temp.root, agent, &error));
	UAM_ASSERT(!uam::AgentDefinitionService::DeleteGlobalAgent(temp.root, "../reviewer", &error));
	UAM_ASSERT(uam::AgentDefinitionService::DeleteGlobalAgent(temp.root, "reviewer", &error));
	UAM_ASSERT(!fs::exists(temp.root / "agents" / "reviewer.md"));
}

UAM_TEST(ProviderMarkdownAgentImportIsProviderNeutralAndNeverSilentlyDropsSecurity)
{
	TempDir temp("uam-provider-agent-import");
	ScopedEnvVar isolated_config("XDG_CONFIG_HOME", (temp.root / "xdg").string());
	const fs::path sources = temp.root / "native";
	fs::create_directories(sources);
	const fs::path opencode = sources / "reviewer.md";
	const std::string opencode_text =
	    "---\ndescription: Reviews without editing\nmode: subagent\nmodel: vendor/model\n---\nReview the code and report issues.\n";
	UAM_ASSERT(uam::io::WriteTextFile(opencode, opencode_text));

	const uam::ProviderAgentImportPreview preview =
	    uam::AgentDefinitionService::PreviewProviderAgentImport(uam::provider_ids::kOpenCodeCli, opencode);
	UAM_ASSERT(preview.supported);
	UAM_ASSERT_EQ(preview.suggested_id, std::string("reviewer"));
	UAM_ASSERT_EQ(preview.mode, std::string("subagent"));
	UAM_ASSERT_EQ(preview.ignored_fields, std::vector<std::string>({"model"}));

	uam::ProviderAgentImportRequest request;
	request.provider_id = uam::provider_ids::kOpenCodeCli;
	request.source_path = opencode;
	request.workspace_access = "read";
	std::string error;
	UAM_ASSERT(!uam::AgentDefinitionService::ImportProviderAgent(
	    temp.root / "data", {}, request, nullptr, &error));
	UAM_ASSERT(error.find("acknowledge") != std::string::npos);
	request.acknowledge_ignored_fields = true;
	uam::AgentDefinition imported;
	UAM_ASSERT(uam::AgentDefinitionService::ImportProviderAgent(
	    temp.root / "data", {}, request, &imported, &error));
	UAM_ASSERT_EQ(imported.id, std::string("reviewer"));
	UAM_ASSERT_EQ(imported.workspace_access, std::string("read"));
	UAM_ASSERT(imported.markdown_snapshot.find("vendor/model") == std::string::npos);
	UAM_ASSERT(imported.markdown_snapshot.find("opencode") == std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(opencode), opencode_text);

	// Fields whose loss would change what the agent may do are blocked and named.
	const std::vector<std::tuple<std::string, std::string, std::string>> blocked_sources = {
	    {uam::provider_ids::kOpenCodeCli, "---\ndescription: Restricted\nmode: subagent\nhooks:\n  Stop: []\n---\nReview.\n", "hooks"},
	    {uam::provider_ids::kCopilotCli, "---\nname: copilot-reviewer\ndescription: Restricted\nhooks:\n  PreToolUse: []\n---\nReview.\n", "hooks"},
	    {uam::provider_ids::kGeminiCli, "---\nname: gemini-reviewer\ndescription: Restricted\nkind: remote\n---\nReview.\n", "kind"},
	    {uam::provider_ids::kClaudeCli, "---\nname: claude-reviewer\ndescription: Restricted\nisolation: worktree\n---\nReview.\n", "isolation"},
	};
	for (std::size_t index = 0; index < blocked_sources.size(); ++index)
	{
		const auto& [provider, text, field] = blocked_sources[index];
		const fs::path source = sources / ("blocked-" + std::to_string(index) + ".md");
		UAM_ASSERT(uam::io::WriteTextFile(source, text));
		const auto blocked = uam::AgentDefinitionService::PreviewProviderAgentImport(provider, source);
		UAM_ASSERT(!blocked.supported);
		UAM_ASSERT_EQ(blocked.security_fields, std::vector<std::string>{field});
		UAM_ASSERT(blocked.error.starts_with(field + ":"));
	}
	// Restrictions UAM can only approximate require acknowledgment, never silent omission.
	const std::vector<std::tuple<std::string, std::string, std::string>> acknowledged = {
	    {uam::provider_ids::kCopilotCli, "---\nname: copilot-reviewer\ndescription: Restricted\ntools: [read]\n---\nReview.\n", "tools"},
	    {uam::provider_ids::kGeminiCli, "---\nname: gemini-reviewer\ndescription: Restricted\nkind: local\nmax_turns: 4\ntimeout_mins: 2\n---\nReview.\n", "max_turns"},
	    {uam::provider_ids::kClaudeCli, "---\nname: claude-reviewer\ndescription: Restricted\ndisallowedTools: [Edit]\n---\nReview.\n", "disallowedTools"},
	};
	for (std::size_t index = 0; index < acknowledged.size(); ++index)
	{
		const auto& [provider, text, field] = acknowledged[index];
		const fs::path source = sources / ("acknowledged-" + std::to_string(index) + ".md");
		UAM_ASSERT(uam::io::WriteTextFile(source, text));
		const auto preview = uam::AgentDefinitionService::PreviewProviderAgentImport(provider, source);
		UAM_ASSERT(preview.supported);
		UAM_ASSERT(std::ranges::find(preview.ignored_fields, field) != preview.ignored_fields.end());
		UAM_ASSERT(!preview.notes.empty());
		uam::ProviderAgentImportRequest acknowledged_request;
		acknowledged_request.provider_id = provider;
		acknowledged_request.source_path = source;
		acknowledged_request.workspace_access = "read";
		UAM_ASSERT(!uam::AgentDefinitionService::ImportProviderAgent(temp.root / "data", {}, acknowledged_request, nullptr, &error));
		UAM_ASSERT(error.find("acknowledge") != std::string::npos);
	}
	const fs::path copilot_read_only = sources / "acknowledged-0.md";
	UAM_ASSERT_EQ(uam::AgentDefinitionService::PreviewProviderAgentImport(uam::provider_ids::kCopilotCli, copilot_read_only).max_workspace_access, std::string("read"));
}

UAM_TEST(CopilotGeminiAndClaudeAgentImportsRemainSubagentsWithExplicitUamAccess)
{
	TempDir temp("uam-provider-agent-import-modes");
	const fs::path sources = temp.root / "native";
	fs::create_directories(sources);
	const fs::path copilot = sources / "docs.agent.md";
	const fs::path gemini = sources / "gemini-agent.md";
	const fs::path claude = sources / "claude-agent.md";
	UAM_ASSERT(uam::io::WriteTextFile(copilot,
	    "---\nname: Docs Writer\ndescription: Writes documentation\n---\nWrite concise documentation.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(gemini,
	    "---\nname: gemini-helper\ndescription: Investigates code\nkind: local\n---\nInvestigate and report.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(claude,
	    "---\nname: claude-helper\ndescription: Reviews code\nmodel: inherit\n---\nReview and report.\n"));

	for (const auto& [provider, source, expected_id, access] :
	     std::vector<std::tuple<std::string, fs::path, std::string, std::string>>{
	         {uam::provider_ids::kCopilotCli, copilot, "docs", "write"},
	         {uam::provider_ids::kGeminiCli, gemini, "gemini-helper", "read"},
	         {uam::provider_ids::kClaudeCli, claude, "claude", "read"}})
	{
		const auto preview = uam::AgentDefinitionService::PreviewProviderAgentImport(provider, source);
		UAM_ASSERT(preview.supported);
		UAM_ASSERT_EQ(preview.mode, std::string("subagent"));
		if (provider == uam::provider_ids::kClaudeCli)
		{
			UAM_ASSERT_EQ(preview.ignored_fields, std::vector<std::string>({"model"}));
		}
		uam::ProviderAgentImportRequest request;
		request.provider_id = provider;
		request.source_path = source;
		request.canonical_id = expected_id;
		request.workspace_access = access;
		request.acknowledge_ignored_fields = !preview.ignored_fields.empty();
		uam::AgentDefinition imported;
		std::string error;
		UAM_ASSERT(uam::AgentDefinitionService::ImportProviderAgent(
		    temp.root / "data", {}, request, &imported, &error));
		UAM_ASSERT_EQ(imported.id, expected_id);
		UAM_ASSERT_EQ(imported.mode, std::string("subagent"));
		UAM_ASSERT_EQ(imported.workspace_access, access);
	}
}

UAM_TEST(ProviderAgentRuntimeAdaptersAreIsolatedExactAndPermissionMediated)
{
	TempDir temp("uam-provider-agent-runtime-adapters");
	uam::ProviderAgentRuntimeAdapter opencode;
	uam::ProviderAgentRuntimeAdapter copilot;
	std::string error;
	UAM_ASSERT(uam::AgentDefinitionService::PrepareRuntimeAdapter(
	    temp.root, "chat-one", uam::provider_ids::kOpenCodeCli, "reviewer",
	    "Review without changing UAM permissions.", &opencode, &error));
	UAM_ASSERT_EQ(opencode.execution_capability, std::string("opencode-native-agent-config"));
	UAM_ASSERT(!opencode.inject_in_prompt);
	UAM_ASSERT_EQ(opencode.launch_environment.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(opencode.launch_environment.front().first, std::string("OPENCODE_CONFIG_DIR"));
	const nlohmann::json opencode_config = nlohmann::json::parse(
	    uam::io::ReadTextFile(opencode.directory / "opencode.json"));
	UAM_ASSERT_EQ(opencode_config["permission"].value("*", ""), std::string("ask"));
	UAM_ASSERT_EQ(opencode_config["permission"].value("task", ""), std::string("deny"));
	UAM_ASSERT_EQ(opencode_config["permission"].value("uam-computer_computer_observe", ""),
	              std::string("allow"));
	UAM_ASSERT_EQ(opencode_config["permission"].value("uam-computer_computer_action", ""),
	              std::string("allow"));
	UAM_ASSERT_EQ(opencode_config["experimental"].value("mcp_timeout", 0), 120000);
	const std::string opencode_agent = uam::io::ReadTextFile(
	    opencode.directory / "agent" /
	    ("uam-" + opencode.directory.filename().string() + ".md"));
	UAM_ASSERT(uam::strings::Contains(opencode_agent,
	                                  "uam-computer_computer_observe: allow"));
	UAM_ASSERT(uam::strings::Contains(opencode_agent,
	                                  "uam-computer_computer_action: allow"));
	UAM_ASSERT_EQ(opencode_config.value("subagent_depth", -1), 0);

	UAM_ASSERT(uam::AgentDefinitionService::PrepareRuntimeAdapter(
	    temp.root, "chat-one", uam::provider_ids::kCopilotCli, "reviewer",
	    "Review without changing UAM permissions.", &copilot, &error));
	UAM_ASSERT_EQ(copilot.execution_capability, std::string("copilot-native-agent-plugin"));
	UAM_ASSERT(!copilot.inject_in_prompt);
	UAM_ASSERT(copilot.directory != opencode.directory);
	UAM_ASSERT(std::ranges::find(copilot.launch_arguments, std::string("--agent")) !=
	           copilot.launch_arguments.end());
	UAM_ASSERT(std::ranges::find(
	    copilot.launch_arguments,
	    std::string("--excluded-tools=task,read_agent,list_agents,write_agent")) !=
	           copilot.launch_arguments.end());

	for (const char* provider : {uam::provider_ids::kGeminiCli,
	                             uam::provider_ids::kCodexCli,
	                             uam::provider_ids::kClaudeCli})
	{
		uam::ProviderAgentRuntimeAdapter generic;
		UAM_ASSERT(uam::AgentDefinitionService::PrepareRuntimeAdapter(
		    temp.root, "chat-one", provider, "reviewer", "Review.", &generic, &error));
		UAM_ASSERT_EQ(generic.execution_capability, std::string("uam-prompt-injected"));
		UAM_ASSERT(generic.inject_in_prompt);
		UAM_ASSERT(generic.directory.empty());
		UAM_ASSERT(generic.launch_arguments.empty());
		UAM_ASSERT(generic.launch_environment.empty());
	}
}

#if !defined(_WIN32)
UAM_TEST(AgentDefinitionDiscoveryRejectsLinkedFilesAndWorkspaceAgentAncestors)
{
	TempDir temp("uam-agent-definition-links");
	const fs::path external = temp.root / "external";
	const fs::path global_root = temp.root / "agents";
	fs::create_directories(external / "agents");
	fs::create_directories(global_root);
	const std::string definition =
	    "---\nversion: 1\nname: escaped\ndescription: Escaped\nmode: primary\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\nNever load through a link.\n";
	UAM_ASSERT(uam::io::WriteTextFile(external / "escaped.md", definition));
	fs::create_symlink(external / "escaped.md", global_root / "escaped.md");

	const fs::path workspace = temp.root / "workspace";
	fs::create_directories(workspace);
	UAM_ASSERT(uam::io::WriteTextFile(external / "agents" / "escaped.md", definition));
	fs::create_directory_symlink(external, workspace / ".uam");

	const uam::AgentDefinitionCatalog catalog = uam::AgentDefinitionService::Load(temp.root, workspace);
	UAM_ASSERT(std::ranges::find(catalog.definitions, std::string("escaped"), &uam::AgentDefinition::id) == catalog.definitions.end());
	UAM_ASSERT(catalog.errors.size() >= static_cast<std::size_t>(2));

	TempDir dangling("uam-agent-definition-dangling-root");
	fs::create_directories(dangling.root / "data");
	fs::create_directory_symlink(dangling.root / "missing-target", dangling.root / "data" / "agents");
	const uam::AgentDefinitionCatalog dangling_catalog = uam::AgentDefinitionService::Load(dangling.root / "data", {});
	UAM_ASSERT(std::ranges::any_of(dangling_catalog.errors, [](const std::string& error) {
		return error.find("agent root is linked") != std::string::npos;
	}));
}
#endif

UAM_TEST(AgentRunSchedulerLaunchesThePersistedDefinitionSnapshot)
{
	TempDir temp("uam-agent-scheduler-definition-change");
	const fs::path workspace = temp.root / "workspace";
	const fs::path data_root = temp.root / "data";
	const fs::path agents = data_root / "agents";
	fs::create_directories(agents);
	const fs::path agent_path = agents / "reviewer.md";
	UAM_ASSERT(uam::io::WriteTextFile(agent_path,
	    "---\nversion: 1\nname: reviewer\ndescription: Review\nmode: subagent\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\nReview carefully.\n"));

	uam::AppState app;
	app.data_root = data_root;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession root;
	root.id = "root-chat";
	root.provider_id = uam::provider_ids::kClaudeCli;
	root.folder_id = "remote-workspace";
	root.execution_host_id = "ssh-homelab";
	root.workspace_directory = workspace.string();
	app.folders.push_back({root.folder_id, "Remote workspace", root.workspace_directory,
	                       false, root.execution_host_id});
	app.chats.push_back(root);

	std::string run_id;
	std::string error;
	UAM_ASSERT(uam::AgentRunScheduler::Enqueue(app, root.id, "", "reviewer", "Review this.", &run_id, &error));
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("queued"));
	UAM_ASSERT_EQ(app.queued_agent_run_ids.front(), run_id);
	UAM_ASSERT(!app.chats.back().agent_run_id.empty());
	UAM_ASSERT_EQ(app.chats.back().folder_id, root.folder_id);
	UAM_ASSERT_EQ(app.chats.back().execution_host_id, root.execution_host_id);
	UAM_ASSERT_EQ(app.chats.back().workspace_directory, root.workspace_directory);
	UAM_ASSERT_EQ(uam::AgentRunLedger::LoadAll(app.data_root).runs.front().status, std::string("queued"));
	const std::string transcript_id = app.chats.back().id;
	const std::string saved_hash = app.agent_runs.front().definition_hash;
	const std::string saved_snapshot = app.agent_runs.front().definition_snapshot;
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = transcript_id;
	session->provider_id = app.chats.back().provider_id;
	session->processing = true;
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::io::WriteTextFile(agent_path,
	    "---\nversion: 1\nname: reviewer\ndescription: Changed\nmode: subagent\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\nDifferent instructions.\n"));
	UAM_ASSERT(uam::AgentRunScheduler::Poll(app));
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT_EQ(app.acp_sessions.front()->queued_user_prompts.size(), static_cast<std::size_t>(1));
	const auto& queued = app.acp_sessions.front()->queued_user_prompts.front();
	UAM_ASSERT_EQ(queued.uam_agent_definition_hash, saved_hash);
	UAM_ASSERT_EQ(queued.uam_agent_definition_snapshot, saved_snapshot);
	UAM_ASSERT_EQ(queued.uam_agent_instructions, std::string("Review carefully."));
	UAM_ASSERT(queued.uam_agent_instructions.find("Different instructions") == std::string::npos);
}

UAM_TEST(AgentRunSchedulerRejectsCyclesDepthFanoutAndCancelsDescendants)
{
	TempDir temp("uam-agent-scheduler-bounds");
	const fs::path workspace = temp.root / "workspace";
	const fs::path agents = workspace / ".uam" / "agents";
	fs::create_directories(agents);
	UAM_ASSERT(uam::io::WriteTextFile(agents / "parent.md",
	    "---\nversion: 1\nname: parent\ndescription: Parent\nmode: both\nworkspaceAccess: write\nskills: []\ndelegates: [child]\n---\nParent.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(agents / "child.md",
	    "---\nversion: 1\nname: child\ndescription: Child\nmode: both\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\nChild.\n"));

	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession root;
	root.id = "root-chat";
	root.provider_id = uam::provider_ids::kClaudeCli;
	root.workspace_directory = workspace.string();
	app.chats.push_back(root);
	const uam::AgentDefinitionCatalog catalog = uam::AgentDefinitionService::Load(app.data_root, workspace);
	const auto parent_definition = std::ranges::find(catalog.definitions, std::string("parent"), &uam::AgentDefinition::id);
	UAM_ASSERT(parent_definition != catalog.definitions.end());

	AgentRun parent;
	parent.id = uam::AgentRunLedger::NewRunId();
	parent.root_chat_id = root.id;
	parent.transcript_chat_id = "parent-transcript";
	parent.agent_id = "parent";
	parent.definition_hash = parent_definition->definition_hash;
	parent.definition_snapshot = parent_definition->markdown_snapshot;
	parent.definition_instructions = parent_definition->instructions;
	parent.delegates_snapshot = parent_definition->delegates;
	parent.provider_id = root.provider_id;
	parent.task = "Parent task";
	parent.effective_workspace_access = "write";
	parent.status = "running";
	parent.depth = 1;
	parent.created_at = uam::time::TimestampNow();
	parent.updated_at = parent.created_at;
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, parent));
	app.agent_runs.push_back(parent);

	std::string child_id;
	std::string error;
	UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(app, root.id, parent.id, "parent", "Cycle", nullptr, &error));
	UAM_ASSERT(error.find("cycles") != std::string::npos);
	UAM_ASSERT(uam::AgentRunScheduler::Enqueue(app, root.id, parent.id, "child", "Child task", &child_id, &error));
	AgentRun* child = &app.agent_runs.back();
	UAM_ASSERT_EQ(child->depth, 2);
	UAM_ASSERT_EQ(child->effective_workspace_access, std::string("read"));
	child->status = "running";
	UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(app, root.id, child->id, "parent", "Too deep", nullptr, &error));
	UAM_ASSERT(error.find("two levels") != std::string::npos);

	const AgentRun extra_template = *child;
	for (int index = 0; index < 3; ++index)
	{
		AgentRun extra = extra_template;
		extra.id = uam::AgentRunLedger::NewRunId();
		extra.transcript_chat_id = "extra-" + std::to_string(index);
		extra.status = "completed";
		app.agent_runs.push_back(std::move(extra));
	}
	UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(app, root.id, parent.id, "child", "Fifth child", nullptr, &error));
	UAM_ASSERT(error.find("four direct children") != std::string::npos);

	UAM_ASSERT(uam::AgentRunScheduler::CancelTree(app, parent.id, &error));
	for (const AgentRun& run : app.agent_runs)
	{
		if (run.id == parent.id || run.id == child_id) UAM_ASSERT_EQ(run.status, std::string("cancelled"));
	}
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
}

UAM_TEST(AgentRunCancellationPreservesAnUnconfirmedRemoteManagedTurn)
{
	TempDir temp("uam-agent-cancel-unconfirmed-remote-stop");
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession root;
	root.id = "managed-root";
	ChatSession transcript;
	transcript.id = "managed-transcript";
	transcript.execution_host_id = "ssh-test";
	transcript.remote_turn_reconnect_pending = true;
	app.chats = {root, transcript};

	AgentRun run;
	run.id = uam::AgentRunLedger::NewRunId();
	run.root_chat_id = root.id;
	run.transcript_chat_id = transcript.id;
	run.agent_id = "reviewer";
	run.provider_id = uam::provider_ids::kCodexCli;
	run.definition_snapshot = "Review safely.";
	run.task = "Review the remote turn.";
	run.effective_workspace_access = "read";
	run.status = "running";
	run.depth = 1;
	run.created_at = uam::time::TimestampNow();
	run.updated_at = run.created_at;
	app.chats.back().agent_run_id = run.id;
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
	app.agent_runs.push_back(run);

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = transcript.id;
	session->managed_agent_run_id = run.id;
	session->managed_launch_attempted = true;
	session->running = true;
	session->processing = true;
	session->prompt_request_id = 7;
	std::string process_error;
#if defined(_WIN32)
	const std::vector<std::string> argv = {
	    "cmd.exe", "/d", "/s", "/c", "set /p line= & exit /b 70"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "IFS= read -r line; exit 70"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(
	    *session, temp.root, argv, &process_error));
	app.acp_sessions.push_back(std::move(session));

	std::string error;
	UAM_ASSERT(!uam::AgentRunScheduler::CancelTree(app, run.id, &error));
	UAM_ASSERT(uam::strings::Contains(error, "stopping"));
	UAM_ASSERT(app.acp_sessions.front()->remote_stop_pending);
	for (int attempt = 0; attempt < 100 && !app.pending_acp_remote_stops.empty(); ++attempt)
	{
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(app.pending_acp_remote_stops.empty());
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(app.acp_sessions.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(app.chats.back().remote_turn_reconnect_pending);
	UAM_ASSERT(app.acp_sessions.front()->processing);
	UAM_ASSERT(app.acp_sessions.front()->recovering_remote_turn);
	UAM_ASSERT(app.acp_sessions.front()->reconnect_pending);
	const auto saved = uam::AgentRunLedger::LoadAll(app.data_root).runs;
	UAM_ASSERT_EQ(saved.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(saved.front().status, std::string("running"));
}

UAM_TEST(AgentRunDeadlinePreservesAnUnconfirmedRemoteManagedTurn)
{
	TempDir temp("uam-agent-deadline-unconfirmed-remote-stop");
	uam::AppState app;
	app.data_root = temp.root / "data";
	// The remote identity selects the stop protocol only; no SSH host or provider launcher is configured.
	app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
	struct Cleanup
	{
		uam::AppState& app;
		~Cleanup()
		{
			uam::FinalizePendingAcpRemoteStopsForExit(app);
			uam::FastStopAcpSessionsForExit(app);
		}
	} cleanup{app};
	ChatSession root;
	root.id = "deadline-root";
	root.provider_id = uam::provider_ids::kCodexCli;
	root.created_at = uam::time::TimestampNow();
	root.updated_at = root.created_at;
	root.messages_loaded = true;
	ChatDomainService().AddMessage(root, MessageRole::User, "Review until the deadline.");
	ChatSession transcript;
	transcript.id = "deadline-transcript";
	transcript.provider_id = root.provider_id;
	transcript.execution_host_id = "ssh-test";
	transcript.remote_turn_reconnect_pending = true;
	transcript.created_at = root.created_at;
	transcript.updated_at = root.updated_at;
	app.chats = {root, transcript};

	AgentRun run;
	run.id = uam::AgentRunLedger::NewRunId();
	run.root_chat_id = root.id;
	run.transcript_chat_id = transcript.id;
	run.agent_id = "reviewer";
	run.provider_id = root.provider_id;
	run.definition_snapshot = "Review safely.";
	run.task = "Review until the deadline.";
	run.effective_workspace_access = "read";
	run.status = "running";
	run.depth = 1;
	run.expected_turn_serial = 1;
	run.started_at_epoch_ms = 1000;
	run.deadline_at_epoch_ms = 2000;
	run.created_at = root.created_at;
	run.started_at = root.created_at;
	run.updated_at = root.created_at;
	run.result_delivery_id = run.id;
	run.deliver_result_to_root_chat = true;
	app.chats.back().agent_run_id = run.id;
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.back()));
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
	app.agent_runs.push_back(run);
	app.agent_run_deadline_steady_ms[run.id] = 2000;

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = transcript.id;
	session->provider_id = run.provider_id;
	session->process_execution_host_id = transcript.execution_host_id;
	session->managed_agent_run_id = run.id;
	session->managed_launch_attempted = true;
	session->running = true;
	session->processing = true;
	session->turn_serial = 1;
	session->prompt_request_id = 7;
	std::string process_error;
#if defined(_WIN32)
	const std::vector<std::string> argv = {
	    "cmd.exe", "/d", "/s", "/c", "set /p line= & exit /b 70"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "IFS= read -r line; exit 70"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(
	    *session, temp.root, argv, &process_error));
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(app, 2000));
	UAM_ASSERT_EQ(app.acp_sessions.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(app.acp_sessions.front()->remote_stop_pending);
	UAM_ASSERT_EQ(app.pending_acp_remote_stops.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.pending_acp_remote_stops.front()->chat_id, transcript.id);
	// Capture the deadline transition before observing the private proxy's failed stop receipt.
	const std::string status_while_stopping = app.agent_runs.front().status;
	const bool deadline_while_stopping = app.agent_run_deadline_steady_ms.contains(run.id);
	const bool delivered_while_stopping = app.agent_runs.front().root_result_delivered;
	const std::size_t parent_messages_while_stopping = app.chats.front().messages.size();
	for (int attempt = 0; attempt < 100 && !app.pending_acp_remote_stops.empty(); ++attempt)
	{
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(app.pending_acp_remote_stops.empty());
	UAM_ASSERT_EQ(app.acp_sessions.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(app.acp_sessions.front()->remote_stop_unconfirmed);
	UAM_ASSERT(app.acp_sessions.front()->processing);
	UAM_ASSERT(app.acp_sessions.front()->recovering_remote_turn);
	UAM_ASSERT_EQ(app.acp_sessions.front()->managed_agent_run_id, run.id);
	// An expired deadline cannot release this run's scheduler slot or publish its result while Stop is unconfirmed.
	UAM_ASSERT_EQ(status_while_stopping, std::string("running"));
	UAM_ASSERT(deadline_while_stopping);
	UAM_ASSERT(!delivered_while_stopping);
	UAM_ASSERT_EQ(parent_messages_while_stopping, root.messages.size());
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT(app.agent_run_deadline_steady_ms.contains(run.id));
	UAM_ASSERT(!app.agent_runs.front().root_result_delivered);
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(app.chats.front().messages, root.messages);
	UAM_ASSERT(app.chats.back().remote_turn_reconnect_pending);
	const auto saved_runs = uam::AgentRunLedger::LoadAll(app.data_root).runs;
	UAM_ASSERT_EQ(saved_runs.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(saved_runs.front().status, std::string("running"));
	UAM_ASSERT(!saved_runs.front().root_result_delivered);
	const auto saved_root = ChatRepository::LoadLocalChat(app.data_root, root.id);
	UAM_ASSERT(saved_root.has_value());
	UAM_ASSERT_EQ(saved_root->messages, root.messages);
}

UAM_TEST(AgentRunCancellationRetriesWithoutPublishingAPhantomTerminalState)
{
	TempDir temp("uam-agent-cancel-transactional");
	uam::AppState app;
	const fs::path data_root = temp.root / "data";
	app.data_root = data_root;

	ChatSession root;
	root.id = "managed-root";
	ChatSession transcript;
	transcript.id = "managed-transcript";
	app.chats = {root, transcript};

	AgentRun run;
	run.id = uam::AgentRunLedger::NewRunId();
	run.root_chat_id = root.id;
	run.transcript_chat_id = transcript.id;
	run.agent_id = "reviewer";
	run.provider_id = uam::provider_ids::kCodexCli;
	run.definition_snapshot = "Review safely.";
	run.task = "Review the turn.";
	run.effective_workspace_access = "read";
	run.status = "running";
	run.depth = 1;
	run.created_at = uam::time::TimestampNow();
	run.updated_at = run.created_at;
	app.chats.back().agent_run_id = run.id;
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
	app.agent_runs.push_back(run);

	const fs::path blocked_root = temp.root / "not-a-directory";
	UAM_ASSERT(uam::io::WriteTextFile(blocked_root, "blocked"));
	app.data_root = blocked_root;
	std::string error;
	UAM_ASSERT(!uam::AgentRunScheduler::CancelTree(app, run.id, &error));
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT(app.agent_runs.front().finished_at.empty());
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(2));

	app.data_root = data_root;
	UAM_ASSERT(uam::AgentRunScheduler::CancelTree(app, run.id, &error));
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("cancelled"));
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	const auto saved = uam::AgentRunLedger::LoadAll(app.data_root).runs;
	UAM_ASSERT_EQ(saved.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(saved.front().status, std::string("cancelled"));
}

UAM_TEST(AgentRunQueuedCancellationRetriesWithoutLaunchingAfterSaveFailure)
{
	TempDir temp("uam-agent-cancel-transactional");
	uam::AppState app;
	const fs::path data_root = temp.root / "data";
	app.data_root = data_root;

	ChatSession root;
	root.id = "managed-root";
	ChatSession transcript;
	transcript.id = "managed-transcript";
	app.chats = {root, transcript};

	AgentRun run;
	run.id = uam::AgentRunLedger::NewRunId();
	run.root_chat_id = root.id;
	run.transcript_chat_id = transcript.id;
	run.agent_id = "reviewer";
	run.provider_id = uam::provider_ids::kCodexCli;
	run.definition_snapshot = "Review safely.";
	run.task = "Review the turn.";
	run.effective_workspace_access = "read";
	run.status = "queued";
	run.depth = 1;
	run.created_at = uam::time::TimestampNow();
	run.updated_at = run.created_at;
	app.chats.back().agent_run_id = run.id;
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
	app.agent_runs.push_back(run);
	app.queued_agent_run_ids.push_back(run.id);

	const fs::path blocked_root = temp.root / "not-a-directory";
	UAM_ASSERT(uam::io::WriteTextFile(blocked_root, "blocked"));
	app.data_root = blocked_root;
	std::string error;
	UAM_ASSERT(!uam::AgentRunScheduler::CancelTree(app, run.id, &error));
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("queued"));
	UAM_ASSERT(app.agent_runs.front().finished_at.empty());
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(2));

	UAM_ASSERT_EQ(app.queued_agent_run_ids.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(app.pending_agent_run_cancellation_ids.contains(run.id));
	(void)uam::AgentRunScheduler::PollAtForTests(app, 1000);
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("queued"));
	UAM_ASSERT_EQ(app.queued_agent_run_ids.size(), static_cast<std::size_t>(1));
	app.data_root = data_root;
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(app, 1001));
	UAM_ASSERT(app.queued_agent_run_ids.empty());
	UAM_ASSERT(app.pending_agent_run_cancellation_ids.empty());
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("cancelled"));
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	const auto saved = uam::AgentRunLedger::LoadAll(app.data_root).runs;
	UAM_ASSERT_EQ(saved.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(saved.front().status, std::string("cancelled"));
}

UAM_TEST(AgentRunCancellationWaitsForAConfirmedRemoteStopMarkerSave)
{
	TempDir temp("uam-agent-cancel-stop-save-retry");
	uam::AppState app;
	const fs::path data_root = temp.root / "data";
	app.data_root = data_root;

	ChatSession root;
	root.id = "managed-root";
	ChatSession transcript;
	transcript.id = "managed-transcript";
	transcript.execution_host_id = "ssh-test";
	transcript.remote_turn_reconnect_pending = true;
	app.chats = {root, transcript};

	AgentRun run;
	run.id = uam::AgentRunLedger::NewRunId();
	run.root_chat_id = root.id;
	run.transcript_chat_id = transcript.id;
	run.agent_id = "reviewer";
	run.provider_id = uam::provider_ids::kCodexCli;
	run.definition_snapshot = "Review safely.";
	run.task = "Review the remote turn.";
	run.effective_workspace_access = "read";
	run.status = "running";
	run.depth = 1;
	run.created_at = uam::time::TimestampNow();
	run.updated_at = run.created_at;
	app.chats.back().agent_run_id = run.id;
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.back()));
	app.agent_runs.push_back(run);

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = transcript.id;
	session->managed_agent_run_id = run.id;
	session->managed_launch_attempted = true;
	session->running = true;
	session->processing = true;
	session->prompt_request_id = 7;
	std::string process_error;
#if defined(_WIN32)
	const std::vector<std::string> argv = {
	    "cmd.exe", "/d", "/s", "/c", "set /p line= & exit /b 0"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "IFS= read -r line; exit 0"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(
	    *session, temp.root, argv, &process_error));
	app.acp_sessions.push_back(std::move(session));

	const fs::path blocked_root = temp.root / "not-a-directory";
	UAM_ASSERT(uam::io::WriteTextFile(blocked_root, "blocked"));
	app.data_root = blocked_root;
	std::string error;
	UAM_ASSERT(!uam::AgentRunScheduler::CancelTree(app, run.id, &error));
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT(app.acp_sessions.front()->managed_cancellation_pending);
	UAM_ASSERT(!app.acp_sessions.front()->remote_stop_pending);
	for (int attempt = 0; attempt < 100 && !app.pending_acp_remote_stops.empty(); ++attempt)
	{
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(app.pending_acp_remote_stops.empty());
	UAM_ASSERT(app.pending_chat_save_at_by_chat_id.contains(transcript.id));
	UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(app, 1000));
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("running"));

	app.data_root = data_root;
	uam::FlushPendingChatSaves(app, true);
	UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
	(void)uam::AgentRunScheduler::PollAtForTests(app, 1001);
	for (int attempt = 0; attempt < 100 && !app.pending_acp_remote_stops.empty(); ++attempt)
	{
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(app, 1002));
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("cancelled"));
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(app.acp_sessions.empty());
}

UAM_TEST(AgentRunSchedulerKeepsMixedProviderChildrenInsideTheParentAccessCeiling)
{
	TempDir temp("uam-agent-mixed-provider-matrix");
	const fs::path workspace = temp.root / "workspace";
	const fs::path agents = workspace / ".uam" / "agents";
	fs::create_directories(agents);
	UAM_ASSERT(uam::io::WriteTextFile(agents / "orchestrator.md",
	    "---\nversion: 1\nname: orchestrator\ndescription: Read-only parent\nmode: both\nworkspaceAccess: read\nskills: []\ndelegates: [worker]\n---\nDelegate safely.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(agents / "worker.md",
	    "---\nversion: 1\nname: worker\ndescription: Writable worker\nmode: subagent\nworkspaceAccess: write\nskills: []\ndelegates: []\n---\nWork carefully.\n"));

	const std::vector<ProviderProfile> profiles = ProviderProfileStore::BuiltInProfiles();
	std::vector<std::string> providers;
	for (const char* id : {uam::provider_ids::kOpenCodeCli, uam::provider_ids::kCopilotCli,
	                       uam::provider_ids::kGeminiCli, uam::provider_ids::kCodexCli,
	                       uam::provider_ids::kClaudeCli})
	{
		if (std::ranges::any_of(profiles, [id](const ProviderProfile& profile) { return profile.id == id; }))
		{
			providers.emplace_back(id);
		}
	}
	UAM_ASSERT(!providers.empty());
	const uam::AgentDefinitionCatalog catalog = uam::AgentDefinitionService::Load(temp.root / "definitions", workspace);
	const auto parent_definition = std::ranges::find(catalog.definitions, std::string("orchestrator"), &uam::AgentDefinition::id);
	UAM_ASSERT(parent_definition != catalog.definitions.end());

	for (const std::string& parent_provider : providers)
	{
		for (const std::string& child_provider : providers)
		{
			uam::AppState app;
			app.data_root = temp.root / "runs" / parent_provider / child_provider;
			app.provider_profiles = profiles;
			ChatSession root;
			root.id = "root-" + parent_provider + "-" + child_provider;
			root.provider_id = parent_provider;
			root.workspace_directory = workspace.string();
			root.uam_agent_id = "orchestrator";
			app.chats.push_back(root);

			AgentRun parent;
			parent.id = uam::AgentRunLedger::NewRunId();
			parent.root_chat_id = root.id;
			parent.transcript_chat_id = "parent-transcript";
			parent.agent_id = "orchestrator";
			parent.definition_hash = parent_definition->definition_hash;
			parent.definition_snapshot = parent_definition->markdown_snapshot;
			parent.definition_instructions = parent_definition->instructions;
			parent.delegates_snapshot = parent_definition->delegates;
			parent.provider_id = parent_provider;
			parent.execution_capability =
			    uam::AgentDefinitionService::ExecutionCapabilityForProvider(parent_provider);
			parent.task = "Coordinate.";
			parent.effective_workspace_access = "read";
			parent.status = "running";
			parent.created_at = uam::time::TimestampNow();
			parent.updated_at = parent.created_at;
			app.agent_runs.push_back(parent);

			std::string run_id;
			std::string error;
			// A read-only parent keeps its own provider's enforcement; another provider is refused.
			if (child_provider != parent_provider)
			{
				UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(
				    app, root.id, parent.id, "worker", "Do the child task.", &run_id, &error, child_provider));
				UAM_ASSERT(error.find("own provider") != std::string::npos);
				UAM_ASSERT_EQ(app.agent_runs.size(), std::size_t{1});
				continue;
			}
			// Both routes refuse a custom child whose skills and delegate limits they cannot enforce.
			if (child_provider == uam::provider_ids::kGeminiCli || child_provider == uam::provider_ids::kOpenCodeCli)
			{
				UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(
				    app, root.id, parent.id, "worker", "Do the child task.", &run_id, &error, child_provider));
				UAM_ASSERT(error.find("skills and subagents within this agent's lists") != std::string::npos);
				UAM_ASSERT_EQ(app.agent_runs.size(), std::size_t{1});
				continue;
			}
			UAM_ASSERT(uam::AgentRunScheduler::Enqueue(
			    app, root.id, parent.id, "worker", "Do the child task.", &run_id, &error, child_provider));
			const AgentRun& child = app.agent_runs.back();
			UAM_ASSERT_EQ(child.provider_id, child_provider);
			UAM_ASSERT_EQ(child.effective_workspace_access, std::string("read"));
			UAM_ASSERT_EQ(child.execution_capability,
			              uam::AgentDefinitionService::ExecutionCapabilityForProvider(child_provider));
			UAM_ASSERT_EQ(app.chats.back().approval_mode, std::string(uam::approval_modes::kPlanApprovalMode));
		}
	}
}

UAM_TEST(AgentRunSchedulerRoutesOnlyUnambiguousLeadingAgentMentions)
{
	TempDir temp("uam-agent-mention-routing");
	const fs::path workspace = temp.root / "workspace";
	const fs::path agents = workspace / ".uam" / "agents";
	fs::create_directories(agents);
	UAM_ASSERT(uam::io::WriteTextFile(agents / "reviewer.md",
	    "---\nversion: 1\nname: reviewer\ndescription: Reviewer\nmode: subagent\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\nReview.\n"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession root;
	root.id = "mention-root";
	root.provider_id = uam::provider_ids::kClaudeCli;
	root.workspace_directory = workspace.string();
	root.created_at = uam::time::TimestampNow();
	root.updated_at = root.created_at;
	app.chats.push_back(root);

	bool handled = true;
	std::string error;
	UAM_ASSERT(uam::AgentRunScheduler::TryEnqueueMention(
	    app, root.id, "Please ask @reviewer about this.", &handled, nullptr, &error));
	UAM_ASSERT(!handled);
	UAM_ASSERT(uam::AgentRunScheduler::TryEnqueueMention(
	    app, root.id, "@unknown keep this ordinary", &handled, nullptr, &error));
	UAM_ASSERT(!handled);
	UAM_ASSERT(uam::AgentRunScheduler::TryEnqueueMention(
	    app, root.id, "@@reviewer is ordinary text", &handled, nullptr, &error));
	UAM_ASSERT(!handled);
	UAM_ASSERT(!uam::AgentRunScheduler::TryEnqueueMention(
	    app, root.id, "@reviewer   ", &handled, nullptr, &error));
	UAM_ASSERT(handled);
	UAM_ASSERT(error.find("Add a task") != std::string::npos);

	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	const std::optional<ChatSession> cold_parent = ChatRepository::LoadLocalChat(app.data_root, root.id, false);
	UAM_ASSERT(cold_parent.has_value());
	app.chats.front() = *cold_parent;
	UAM_ASSERT(!app.chats.front().messages_loaded);
	std::string run_id;
	UAM_ASSERT(uam::AgentRunScheduler::TryEnqueueMention(
	    app, root.id, "@reviewer inspect the lifecycle", &handled, &run_id, &error));
	UAM_ASSERT(handled);
	UAM_ASSERT(!run_id.empty());
	UAM_ASSERT_EQ(app.agent_runs.back().task, std::string("inspect the lifecycle"));
	UAM_ASSERT_EQ(app.chats.front().messages.back().content,
	              std::string("@reviewer inspect the lifecycle"));
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	std::vector<ChatSession> summaries = ChatRepository::LoadLocalChatSummaries(app.data_root);
	const std::vector<ChatSession>::const_iterator root_summary = std::ranges::find(summaries, root.id, &ChatSession::id);
	UAM_ASSERT(root_summary != summaries.end());
	app.chats.front() = *root_summary;
	UAM_ASSERT(!app.chats.front().messages_loaded && app.chats.front().messages.empty());
	UAM_ASSERT(uam::AgentRunScheduler::CancelTree(app, run_id, &error));
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(app, 1000));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(app.chats.front().messages.front().content, std::string("@reviewer inspect the lifecycle"));
	const ToolCall& delivered = app.chats.front().messages.back().tool_calls.front();
	UAM_ASSERT_EQ(delivered.id, std::string("uam-agent-result-") + run_id);
	UAM_ASSERT(delivered.is_sub_agent);
	const nlohmann::json result = nlohmann::json::parse(delivered.result_text);
	UAM_ASSERT_EQ(result.value("status", ""), std::string("cancelled"));
	UAM_ASSERT(!result.value("transcriptChatId", "").empty());
	UAM_ASSERT(app.agent_runs.back().root_result_delivered);
	UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(app, 1001));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(2));
	// Retry delivery after a sidebar reload and a lost delivered-ledger update.
	app.agent_runs.back().root_result_delivered = false;
	app.agent_runs.back().root_result_delivery_attempts = 0;
	summaries = ChatRepository::LoadLocalChatSummaries(app.data_root);
	const std::vector<ChatSession>::const_iterator delivered_summary = std::ranges::find(summaries, root.id, &ChatSession::id);
	UAM_ASSERT(delivered_summary != summaries.end());
	app.chats.front() = *delivered_summary;
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(app, 1002));
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, root.id);
	UAM_ASSERT(saved && saved->messages.size() == 2);
	UAM_ASSERT_EQ(saved->messages.front().content, std::string("@reviewer inspect the lifecycle"));
	UAM_ASSERT_EQ(saved->messages.back().tool_calls.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(saved->messages.back().tool_calls.front().id, std::string("uam-agent-result-") + run_id);
	const auto durable_runs = uam::AgentRunLedger::LoadAll(app.data_root).runs;
	const auto durable_run = std::ranges::find(durable_runs, run_id, &AgentRun::id);
	UAM_ASSERT(durable_run != durable_runs.end());
	UAM_ASSERT(durable_run->root_result_delivered);
}

UAM_TEST(AgentRunSchedulerResumesInterruptedRunsAsNewDurableContinuations)
{
	TempDir temp("uam-agent-resume-continuation");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession root;
	root.id = "resume-root";
	root.provider_id = app.provider_profiles.front().id;
	root.folder_id = "homelab-workspace";
	root.execution_host_id = "ssh-homelab";
	root.workspace_directory = "/opt/containers/project";
	root.created_at = uam::time::TimestampNow();
	root.updated_at = root.created_at;
	root.memory_level = "off";
	root.memory_enabled = false;
	app.folders.push_back({root.folder_id, "Homelab workspace", root.workspace_directory,
	                       false, root.execution_host_id});
	app.chats.push_back(root);

	AgentRun old;
	old.id = uam::AgentRunLedger::NewRunId();
	old.root_chat_id = root.id;
	old.transcript_chat_id = "interrupted-transcript";
	old.agent_id = "reviewer";
	old.definition_hash = "snapshot";
	old.definition_snapshot = "snapshot";
	old.definition_instructions = "Review carefully.";
	old.provider_id = root.provider_id;
	old.execution_capability =
	    uam::AgentDefinitionService::ExecutionCapabilityForProvider(root.provider_id);
	old.task = "Original task.";
	old.effective_workspace_access = "read";
	old.status = "interrupted";
	old.created_at = root.created_at;
	old.updated_at = root.updated_at;
	old.finished_at = root.updated_at;
	old.result_delivery_id = old.id;
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, old));
	app.agent_runs.push_back(old);

	ChatSession durable;
	durable.id = old.transcript_chat_id;
	durable.provider_id = old.provider_id;
	durable.folder_id = root.folder_id;
	durable.execution_host_id = "ssh-nas";
	durable.workspace_directory = "/stale/nas/path";
	durable.agent_run_id = old.id;
	durable.created_at = root.created_at;
	durable.updated_at = root.updated_at;
	Message partial;
	partial.role = MessageRole::Assistant;
	partial.content = "Completed the first half.";
	partial.created_at = root.created_at;
	durable.messages.push_back(partial);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, durable));

	std::string resumed_id;
	std::string error;
	UAM_ASSERT(uam::AgentRunScheduler::ResumeInterrupted(
	    app, old.id, &resumed_id, &error));
	UAM_ASSERT(resumed_id != old.id);
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("interrupted"));
	const AgentRun& resumed = app.agent_runs.back();
	UAM_ASSERT_EQ(resumed.id, resumed_id);
	UAM_ASSERT_EQ(resumed.resumed_from_run_id, old.id);
	UAM_ASSERT_EQ(resumed.status, std::string("queued"));
	UAM_ASSERT(resumed.task.find("Continue the interrupted") != std::string::npos);
	UAM_ASSERT_EQ(app.chats.back().messages.back().content,
	              std::string("Completed the first half."));
	UAM_ASSERT_EQ(app.chats.back().folder_id, root.folder_id);
	UAM_ASSERT_EQ(app.chats.back().execution_host_id, root.execution_host_id);
	UAM_ASSERT_EQ(app.chats.back().workspace_directory, root.workspace_directory);
	UAM_ASSERT_EQ(app.chats.back().memory_level, std::string("off"));
	UAM_ASSERT(app.chats.back().native_session_id.empty());
	UAM_ASSERT_EQ(app.queued_agent_run_ids.back(), resumed_id);
	UAM_ASSERT(!uam::AgentRunScheduler::ResumeInterrupted(
	    app, old.id, nullptr, &error));
	const uam::AgentRunLoadResult loaded = uam::AgentRunLedger::LoadAll(app.data_root);
	const auto persisted = std::ranges::find(loaded.runs, resumed_id, &AgentRun::id);
	UAM_ASSERT(persisted != loaded.runs.end());
	UAM_ASSERT_EQ(persisted->resumed_from_run_id, old.id);
}

UAM_TEST(AgentRunSchedulerResumesCachedTranscriptsWithoutLosingColdOrUnsavedHistory)
{
	for (const int mode : {0, 1, 2})
	{
		const bool cold = mode != 1;
		TempDir temp("uam-agent-resume-cached-history");
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		ChatSession root;
		root.id = "resume-root";
		root.provider_id = app.provider_profiles.front().id;
		root.created_at = uam::time::TimestampNow();
		root.updated_at = root.created_at;
		app.chats.push_back(root);
		AgentRun interrupted;
		interrupted.id = uam::AgentRunLedger::NewRunId();
		interrupted.root_chat_id = root.id;
		interrupted.transcript_chat_id = "cached-transcript";
		interrupted.provider_id = root.provider_id;
		interrupted.agent_id = "reviewer";
		interrupted.definition_snapshot = "Review the remaining work.";
		interrupted.task = "Original task.";
		interrupted.effective_workspace_access = "read";
		interrupted.created_at = root.created_at;
		interrupted.updated_at = root.updated_at;
		interrupted.status = "interrupted";
		UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, interrupted));
		app.agent_runs.push_back(interrupted);
		ChatSession transcript;
		transcript.id = interrupted.transcript_chat_id;
		transcript.provider_id = root.provider_id;
		transcript.agent_run_id = interrupted.id;
		transcript.created_at = root.created_at;
		transcript.updated_at = root.updated_at;
		Message partial;
		partial.role = MessageRole::Assistant;
		partial.content = "Already completed work.";
		transcript.messages.push_back(partial);
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, transcript));
		if (cold)
		{
			transcript.messages.clear();
			transcript.messages_loaded = false;
			transcript.persisted_message_count = 1;
		}
		else
		{
			transcript.messages.front().content = "Authoritative unsaved progress.";
		}
		app.chats.push_back(transcript);
		std::string resumed_id;
		std::string error;
		if (mode == 2)
		{
			UAM_ASSERT(fs::remove(AppPaths::UamChatFilePath(app.data_root, transcript.id)));
			UAM_ASSERT(!uam::AgentRunScheduler::ResumeInterrupted(app, interrupted.id, &resumed_id, &error));
			UAM_ASSERT(!error.empty());
			UAM_ASSERT(resumed_id.empty());
			UAM_ASSERT_EQ(app.agent_runs.size(), static_cast<std::size_t>(1));
			UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(2));
			UAM_ASSERT(app.queued_agent_run_ids.empty());
			continue;
		}
		UAM_ASSERT(uam::AgentRunScheduler::ResumeInterrupted(app, interrupted.id, &resumed_id, &error));
		UAM_ASSERT_EQ(app.chats[1].messages_loaded, !cold);
		UAM_ASSERT_EQ(app.chats.back().messages.size(), static_cast<std::size_t>(1));
		UAM_ASSERT_EQ(app.chats.back().messages.front().content,
		    cold ? std::string("Already completed work.") : std::string("Authoritative unsaved progress."));
		std::string load_warning;
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, app.chats.back().id, true, &load_warning);
		if (!saved) throw std::runtime_error("Fresh continuation reload failed: " + load_warning);
		UAM_ASSERT_EQ(saved->messages.size(), static_cast<std::size_t>(1));
		UAM_ASSERT_EQ(saved->messages.front().content, app.chats.back().messages.front().content);
	}
}

UAM_TEST(CodexAndClaudeGenericAgentRunsCancelAndReturnDurableResults)
{
	TempDir temp("uam-generic-agent-cancel-result");
	const fs::path workspace = temp.root / "workspace";
	const fs::path agents = workspace / ".uam" / "agents";
	fs::create_directories(agents);
	UAM_ASSERT(uam::io::WriteTextFile(agents / "reviewer.md",
	    "---\nversion: 1\nname: reviewer\ndescription: Reviewer\nmode: subagent\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\nReview.\n"));
	const std::vector<ProviderProfile> profiles = ProviderProfileStore::BuiltInProfiles();
	for (const char* provider : {uam::provider_ids::kCodexCli,
	                             uam::provider_ids::kClaudeCli})
	{
		uam::AppState app;
		app.data_root = temp.root / provider;
		app.provider_profiles = profiles;
		ChatSession root;
		root.id = std::string("root-") + provider;
		root.provider_id = provider;
		root.workspace_directory = workspace.string();
		root.created_at = uam::time::TimestampNow();
		root.updated_at = root.created_at;
		app.chats.push_back(root);
		std::string run_id;
		std::string error;
		UAM_ASSERT(uam::AgentRunScheduler::Enqueue(
		    app, root.id, {}, "reviewer", "Review this.", &run_id, &error));
		UAM_ASSERT_EQ(app.agent_runs.back().execution_capability,
		              std::string("uam-prompt-injected"));
		UAM_ASSERT(uam::AgentRunScheduler::CancelTree(app, run_id, &error));
		uam::AgentRunResult result;
		UAM_ASSERT(uam::AgentRunScheduler::GetResultForParent(
		    app, run_id, root.id, {}, &result, &error));
		UAM_ASSERT_EQ(result.delivery_id, run_id);
		UAM_ASSERT_EQ(result.status, std::string("cancelled"));
		UAM_ASSERT_EQ(result.diagnostic_code, std::string("user_cancelled"));
		const auto loaded = uam::AgentRunLedger::LoadAll(app.data_root);
		const auto saved = std::ranges::find(loaded.runs, run_id, &AgentRun::id);
		UAM_ASSERT(saved != loaded.runs.end());
		UAM_ASSERT_EQ(saved->status, std::string("cancelled"));
	}
}

UAM_TEST(AgentRunSchedulerTripsAProviderCrashCircuitBeforeLaunchingMoreChildren)
{
	TempDir temp("uam-agent-provider-crash-circuit");
	const fs::path workspace = temp.root / "workspace";
	fs::create_directories(workspace);

	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession root;
	root.id = "root-chat";
	root.provider_id = uam::provider_ids::kOpenCodeCli;
	root.workspace_directory = workspace.string();
	root.created_at = uam::time::TimestampNow();
	root.updated_at = root.created_at;
	app.chats.push_back(root);

	std::string queued_id;
	std::string error;
	UAM_ASSERT(uam::AgentRunScheduler::Enqueue(
	    app, root.id, "", "plan", "Queued after crashes.", &queued_id, &error,
	    uam::provider_ids::kOpenCodeCli));
	for (int index = 0; index < 3; ++index)
	{
		AgentRun crashed;
		crashed.id = uam::AgentRunLedger::NewRunId();
		crashed.root_chat_id = root.id;
		crashed.transcript_chat_id = "crashed-transcript-" + std::to_string(index);
		crashed.agent_id = "plan";
		crashed.definition_hash = "snapshot";
		crashed.definition_snapshot = "snapshot";
		crashed.provider_id = uam::provider_ids::kOpenCodeCli;
		crashed.task = "Crash.";
		crashed.effective_workspace_access = "read";
		crashed.status = "running";
		crashed.created_at = root.created_at;
		crashed.updated_at = root.updated_at;
		UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, crashed));
		app.agent_runs.push_back(crashed);

		ChatSession transcript;
		transcript.id = crashed.transcript_chat_id;
		transcript.provider_id = crashed.provider_id;
		transcript.agent_run_id = crashed.id;
		app.chats.push_back(transcript);
		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = crashed.transcript_chat_id;
		session->provider_id = crashed.provider_id;
		session->managed_agent_run_id = crashed.id;
		session->managed_launch_attempted = true;
		app.acp_sessions.push_back(std::move(session));
	}

	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(app, 100000));
	const auto queued = std::ranges::find(app.agent_runs, queued_id, &AgentRun::id);
	UAM_ASSERT(queued != app.agent_runs.end());
	UAM_ASSERT_EQ(queued->status, std::string("failed"));
	UAM_ASSERT_EQ(queued->diagnostic_code, std::string("provider_crash_circuit_open"));
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(app.acp_sessions.empty());
}

UAM_TEST(UamControlDelegationUsesCapabilityAndRunSnapshotsAcrossProviders)
{
	TempDir temp("uam-control-agent-snapshots");
	const fs::path workspace = temp.root / "workspace";
	const fs::path agents = workspace / ".uam" / "agents";
	fs::create_directories(agents);
	const fs::path parent_path = agents / "parent.md";
	UAM_ASSERT(uam::io::WriteTextFile(parent_path,
	    "---\nversion: 1\nname: parent\ndescription: Parent\nmode: both\nworkspaceAccess: read\nskills: []\ndelegates: [worker]\n---\nDelegate.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(agents / "worker.md",
	    "---\nversion: 1\nname: worker\ndescription: Worker\nmode: subagent\nworkspaceAccess: write\nskills: []\ndelegates: []\n---\nWork.\n"));
	UAM_ASSERT(uam::io::WriteTextFile(agents / "other.md",
	    "---\nversion: 1\nname: other\ndescription: Other\nmode: subagent\nworkspaceAccess: write\nskills: []\ndelegates: []\n---\nOther.\n"));

	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	UAM_ASSERT(!app.provider_profiles.empty());
	ChatSession root;
	root.id = "root-chat";
	root.provider_id = uam::provider_ids::kClaudeCli;
	root.workspace_directory = workspace.string();
	root.uam_control_enabled = true;
	root.command_safety_tier = "off";
	root.created_at = uam::time::TimestampNow();
	root.updated_at = root.created_at;
	app.chats.push_back(root);

	const auto catalog = uam::AgentDefinitionService::Load(app.data_root, workspace);
	const auto definition = std::ranges::find(catalog.definitions, std::string("parent"), &uam::AgentDefinition::id);
	UAM_ASSERT(definition != catalog.definitions.end());
	AgentRun parent;
	parent.id = uam::AgentRunLedger::NewRunId();
	parent.root_chat_id = root.id;
	parent.transcript_chat_id = "parent-transcript";
	parent.agent_id = "parent";
	parent.definition_hash = definition->definition_hash;
	parent.definition_snapshot = definition->markdown_snapshot;
	parent.definition_instructions = definition->instructions;
	parent.skills_snapshot = definition->skills;
	parent.delegates_snapshot = definition->delegates;
	parent.provider_id = root.provider_id;
	parent.execution_capability = "uam-prompt-injected";
	parent.task = "Parent task.";
	parent.effective_workspace_access = "read";
	parent.status = "running";
	parent.created_at = root.created_at;
	parent.updated_at = root.updated_at;
	app.agent_runs.push_back(parent);

	const fs::path capability_directory = temp.root / "capability";
	fs::create_directories(capability_directory);
	uam::UamControlCapability capability;
	capability.id = "capability-id";
	capability.directory = capability_directory;
	capability.chat_id = root.id;
	capability.session_chat_id = parent.transcript_chat_id;
	capability.provider_id = parent.provider_id;
	capability.agent_id = parent.agent_id;
	capability.agent_run_id = parent.id;
	capability.agent_delegates = parent.delegates_snapshot;
	capability.expires_at_epoch_ms = uam::time::SystemEpochMillisecondsNow() + 100000;
	app.uam_control_capabilities.push_back(capability);
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = capability.session_chat_id;
	session->provider_id = capability.provider_id;
	session->running = true;
	session->uam_control_capability_id = capability.id;
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::io::WriteTextFile(parent_path,
	    "---\nversion: 1\nname: parent\ndescription: Changed parent\nmode: both\nworkspaceAccess: write\nskills: []\ndelegates: [other]\n---\nChanged.\n"));
	const nlohmann::json listed = uam::UamControlService::HandleRequestForTests(
	    app, capability.id, {{"requestId", "list-1"}, {"method", "agent_list"}, {"arguments", nlohmann::json::object()}}, 1000);
	UAM_ASSERT(listed.value("ok", false));
	UAM_ASSERT_EQ(listed["result"]["agents"].size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(listed["result"]["agents"][0].value("id", ""), std::string("worker"));

	// The read-only parent may not hand its child to another provider's enforcement.
	const nlohmann::json cross_provider = uam::UamControlService::HandleRequestForTests(
	    app, capability.id,
	    {{"requestId", "delegate-cross"}, {"method", "agent_delegate"},
	     {"arguments", {{"agentId", "worker"}, {"task", "Must not start."}, {"providerId", app.provider_profiles.back().id}}}}, 1001);
	UAM_ASSERT(app.provider_profiles.back().id != root.provider_id);
	UAM_ASSERT(cross_provider.value("error", "").find("own provider") != std::string::npos);
	const std::string child_provider = root.provider_id;
	const nlohmann::json rejected_delegate = uam::UamControlService::HandleRequestForTests(
	    app, capability.id,
	    {{"requestId", "delegate-rejected"}, {"method", "agent_delegate"},
	     {"arguments", {{"agentId", "other"}, {"task", "Must not start."}}}}, 1001);
	UAM_ASSERT(!rejected_delegate.value("ok", true));
	UAM_ASSERT(rejected_delegate.value("error", "").find("saved definition") != std::string::npos);
	UAM_ASSERT_EQ(app.agent_runs.size(), static_cast<std::size_t>(1));
	const nlohmann::json delegated = uam::UamControlService::HandleRequestForTests(
	    app, capability.id,
	    {{"requestId", "delegate-1"}, {"method", "agent_delegate"},
	     {"arguments", {{"agentId", "worker"}, {"task", "Do work."},
	                    {"providerId", child_provider}, {"modelId", "child-model"}}}}, 1002);
	UAM_ASSERT(delegated.value("ok", false));
	const std::string child_id = delegated["result"].value("runId", "");
	const auto child = std::ranges::find(app.agent_runs, child_id, &AgentRun::id);
	UAM_ASSERT(child != app.agent_runs.end());
	UAM_ASSERT_EQ(child->provider_id, child_provider);
	UAM_ASSERT_EQ(child->model_id, std::string("child-model"));
	UAM_ASSERT_EQ(child->effective_workspace_access, std::string("read"));
	const auto saved_child = ChatRepository::LoadLocalChat(app.data_root, child->transcript_chat_id);
	UAM_ASSERT(saved_child.has_value());
	UAM_ASSERT_EQ(saved_child->approval_mode, std::string("plan"));
	UAM_ASSERT_EQ(saved_child->command_safety_tier, std::string("off"));

	const nlohmann::json status = uam::UamControlService::HandleRequestForTests(
	    app, capability.id,
	    {{"requestId", "status-1"}, {"method", "agent_status"}, {"arguments", {{"runId", child_id}}}}, 1003);
	UAM_ASSERT(status.value("ok", false));
	UAM_ASSERT_EQ(status["result"].value("executionCapability", ""),
	              uam::AgentDefinitionService::ExecutionCapabilityForProvider(child_provider));
	UAM_ASSERT_EQ(status["result"].value("definitionHash", ""), child->definition_hash);
	UAM_ASSERT_EQ(status["result"].value("transcriptChatId", ""), child->transcript_chat_id);
	// A read-only caller cannot cancel. A writable caller outside YOLO needs the user's approval.
	app.chats.front().command_safety_tier = "off";
	app.acp_sessions.front()->active_uam_agent_workspace_access = "read";
	const nlohmann::json rejected_cancel = uam::UamControlService::HandleRequestForTests(
	    app, capability.id,
	    {{"requestId", "cancel-rejected"}, {"method", "agent_cancel"},
	     {"arguments", {{"runId", child_id}}}}, 1004);
	UAM_ASSERT(!rejected_cancel.value("ok", true));
	UAM_ASSERT(std::ranges::find(app.agent_runs, child_id, &AgentRun::id)->status != "cancelled");
	app.acp_sessions.front()->active_uam_agent_workspace_access = "write";
	const nlohmann::json cancelled = uam::UamControlService::HandleRequestForTests(
	    app, capability.id,
	    {{"requestId", "cancel-allowed"}, {"method", "agent_cancel"},
	     {"arguments", {{"runId", child_id}}}}, 1005);
	UAM_ASSERT(cancelled.value("pendingApproval", false));
	UAM_ASSERT(std::ranges::find(app.agent_runs, child_id, &AgentRun::id)->status != "cancelled");
	const auto card = uam::UamControlService::PendingApprovalForChat(app, root.id);
	UAM_ASSERT(card.has_value());
	UAM_ASSERT(uam::UamControlService::ResolveApproval(app, root.id, card->request_id_json, {{"uamTool", {"Allow"}}}, nullptr));
	UAM_ASSERT_EQ(std::ranges::find(app.agent_runs, child_id, &AgentRun::id)->status, std::string("cancelled"));
}

UAM_TEST(UamControlTopLevelCustomAgentDelegatesOnlyWithinItsList)
{
	TempDir temp("uam-control-root-delegates");
	const fs::path workspace = temp.root / "workspace";
	const fs::path agents = workspace / ".uam" / "agents";
	fs::create_directories(agents);
	for (const std::string name : {"worker", "other"})
		UAM_ASSERT(uam::io::WriteTextFile(agents / (name + ".md"),
		    "---\nversion: 1\nname: " + name + "\ndescription: Helper\nmode: subagent\nworkspaceAccess: write\nskills: []\ndelegates: []\n---\nHelp.\n"));

	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession root;
	root.id = "root-chat";
	root.provider_id = uam::provider_ids::kClaudeCli;
	root.workspace_directory = workspace.string();
	root.uam_control_enabled = true;
	root.created_at = uam::time::TimestampNow();
	root.updated_at = root.created_at;
	app.chats.push_back(root);

	const fs::path capability_directory = temp.root / "capability";
	fs::create_directories(capability_directory);
	const auto add_capability = [&](const std::string& id, const std::string& agent, std::vector<std::string> delegates)
	{
		uam::UamControlCapability capability;
		capability.id = id;
		capability.directory = capability_directory;
		capability.chat_id = root.id;
		capability.session_chat_id = root.id;
		capability.provider_id = root.provider_id;
		capability.agent_id = agent;
		capability.agent_delegates = std::move(delegates);
		capability.expires_at_epoch_ms = 100000;
		app.uam_control_capabilities.push_back(capability);
	};
	// The root chat's own custom agent: its captured list allows only worker, in every permission mode.
	add_capability("custom-root", "reviewer", {"worker"});
	add_capability("empty-root", "lonely", {});
	add_capability("build-root", "build", {});
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = root.id;
	session->provider_id = root.provider_id;
	session->running = true;
	session->active_uam_agent_workspace_access = "write";
	app.acp_sessions.push_back(std::move(session));
	app.chats.front().command_safety_tier = "yolo";

	const auto call = [&](const std::string& capability, const std::string& id, const std::string& method, nlohmann::json arguments)
	{
		app.acp_sessions.front()->uam_control_capability_id = capability;
		return uam::UamControlService::HandleRequestForTests(app, capability, {{"requestId", id}, {"method", method}, {"arguments", std::move(arguments)}}, 1000);
	};
	const auto listed_ids = [&](const std::string& capability)
	{
		std::vector<std::string> ids;
		const nlohmann::json response = call(capability, capability + "-list", "agent_list", nlohmann::json::object());
		UAM_ASSERT(response.value("ok", false));
		for (const nlohmann::json& agent : response.at("result").at("agents"))
			ids.push_back(agent.value("id", ""));
		return ids;
	};
	const auto custom_agents = listed_ids("custom-root");
	UAM_ASSERT(uam::ranges::Contains(custom_agents, "worker"));
	UAM_ASSERT(!uam::ranges::Contains(custom_agents, "other"));
	UAM_ASSERT(!uam::ranges::Contains(custom_agents, "plan"));
	UAM_ASSERT(listed_ids("empty-root").empty());

	const nlohmann::json refused = call("custom-root", "refused", "agent_delegate", {{"agentId", "other"}, {"task", "Must not start."}});
	UAM_ASSERT_EQ(refused.value("error", ""), std::string("This agent's definition does not allow delegating to other."));
	const nlohmann::json refused_builtin = call("empty-root", "refused-plan", "agent_delegate", {{"agentId", "plan"}, {"task", "Must not start."}});
	UAM_ASSERT_EQ(refused_builtin.value("error", ""), std::string("This agent's definition does not allow delegating to plan."));
	UAM_ASSERT(app.agent_runs.empty());

	UAM_ASSERT(call("custom-root", "allowed", "agent_delegate", {{"agentId", "worker"}, {"task", "Do work."}}).value("ok", false));
	// Build has no list and keeps delegating to any eligible agent; a person's @mention is not the agent's choice.
	UAM_ASSERT(call("build-root", "build-any", "agent_delegate", {{"agentId", "other"}, {"task", "Do other work."}}).value("ok", false));
	UAM_ASSERT_EQ(app.agent_runs.size(), static_cast<std::size_t>(2));
}

UAM_TEST(AgentRunLedgerRecoversBackupAndInterruptsWithoutRelaunch)
{
	TempDir temp("uam-agent-run-ledger");
	AgentRun queued;
	queued.id = uam::AgentRunLedger::NewRunId();
	queued.root_chat_id = "chat-root";
	queued.agent_id = "reviewer";
	queued.definition_hash = "fnv1a64:1234";
	queued.definition_snapshot = "---\nversion: 1\n---\nReview.";
	queued.provider_id = "opencode-cli";
	queued.task = "Review the change.";
	queued.effective_workspace_access = "read";
	queued.status = "queued";
	queued.created_at = uam::time::TimestampNow();
	queued.updated_at = queued.created_at;
	std::string error;
	UAM_ASSERT(uam::AgentRunLedger::Save(temp.root, queued, &error));

	AgentRun running = queued;
	running.id = uam::AgentRunLedger::NewRunId();
	running.status = "running";
	running.started_at = queued.created_at;
	UAM_ASSERT(uam::AgentRunLedger::Save(temp.root, running, &error));
	// A second save creates a known-good retained backup.
	running.expected_turn_serial = 2;
	UAM_ASSERT(uam::AgentRunLedger::Save(temp.root, running, &error));
	const fs::path running_path = temp.root / "agent-runs" / (running.id + ".json");
	const nlohmann::json valid_primary = nlohmann::json::parse(ReadFile(running_path));
	for (const std::string_view field : {"deliverResultToRootChat", "rootResultDelivered",
	                                     "rootResultDeliveryAttempts"})
	{
		nlohmann::json malformed = valid_primary;
		malformed[std::string(field)] = "wrong-type";
		UAM_ASSERT(uam::io::WriteTextFile(running_path, malformed.dump()));
		const uam::AgentRunLoadResult recovered_wrong_type = uam::AgentRunLedger::LoadAll(temp.root);
		const auto recovered_run = std::ranges::find(recovered_wrong_type.runs, running.id, &AgentRun::id);
		UAM_ASSERT(recovered_run != recovered_wrong_type.runs.end());
		UAM_ASSERT_EQ(recovered_run->expected_turn_serial, 0);
	}
	UAM_ASSERT(uam::io::WriteTextFile(running_path, "not-json"));

	uam::AgentRunLoadResult loaded = uam::AgentRunLedger::LoadAll(temp.root);
	UAM_ASSERT_EQ(loaded.runs.size(), static_cast<std::size_t>(2));
	const auto recovered = std::ranges::find(loaded.runs, running.id, &AgentRun::id);
	UAM_ASSERT(recovered != loaded.runs.end());
	UAM_ASSERT_EQ(recovered->expected_turn_serial, 0);
	UAM_ASSERT(uam::AgentRunLedger::MarkNonterminalInterrupted(
	    temp.root, &loaded.runs, "manager_restarted", &loaded.errors));
	UAM_ASSERT(std::ranges::all_of(loaded.runs, [](const AgentRun& run) {
		return run.status == "interrupted" && run.diagnostic_code == "manager_restarted";
	}));

	const uam::AgentRunLoadResult restarted = uam::AgentRunLedger::LoadAll(temp.root);
	UAM_ASSERT_EQ(restarted.runs.size(), static_cast<std::size_t>(2));
	UAM_ASSERT(std::ranges::all_of(restarted.runs, [](const AgentRun& run) {
		return run.status == "interrupted";
	}));
}

UAM_TEST(AgentRunSchedulerEnforcesWallClockDeadlineAndReturnsOneDurableBoundedResult)
{
	TempDir temp("uam-agent-run-deadline");
	uam::AppState app;
	app.data_root = temp.root / "data";

	ChatSession root;
	root.id = "root-chat";
	root.provider_id = "opencode-cli";
	root.created_at = uam::time::TimestampNow();
	root.updated_at = root.created_at;
	app.chats.push_back(root);

	AgentRun run;
	run.id = uam::AgentRunLedger::NewRunId();
	run.root_chat_id = root.id;
	run.transcript_chat_id = "managed-transcript";
	run.agent_id = "reviewer";
	run.definition_hash = "fnv1a64:1234";
	run.definition_snapshot = "---\nversion: 1\n---\nReview.";
	run.provider_id = root.provider_id;
	run.task = "Review until the deadline.";
	run.effective_workspace_access = "read";
	run.status = "running";
	run.depth = 1;
	run.expected_turn_serial = 1;
	run.started_at_epoch_ms = 1000;
	run.deadline_at_epoch_ms = 2000;
	run.created_at = root.created_at;
	run.started_at = root.created_at;
	run.updated_at = root.created_at;
	run.result_delivery_id = run.id;
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
	app.agent_runs.push_back(run);

	ChatSession transcript;
	transcript.id = run.transcript_chat_id;
	transcript.provider_id = run.provider_id;
	transcript.agent_run_id = run.id;
	transcript.created_at = root.created_at;
	transcript.updated_at = root.updated_at;
	Message partial;
	partial.role = MessageRole::Assistant;
	partial.content.assign(20U * 1024U, 'x');
	partial.created_at = root.created_at;
	transcript.messages.push_back(std::move(partial));
	app.chats.push_back(std::move(transcript));

	// Time a person takes to answer the child is not the child's: the limit moves by as long as it waited.
	uam::AcpSessionState& child = uam::acp_detail::EnsureAcpSessionForChat(app, app.chats.back());
	child.running = true;
	child.pending_permission.request_id_json = "1";
	app.agent_run_deadline_steady_ms[run.id] = 2000;
	(void)uam::AgentRunScheduler::PollAtForTests(app, 1900);
	(void)uam::AgentRunScheduler::PollAtForTests(app, 9000);
	UAM_ASSERT_EQ(app.agent_run_deadline_steady_ms.at(run.id), std::int64_t{9100});
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("running"));
	app.acp_sessions.clear();

	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(app, 9100));
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("failed"));
	UAM_ASSERT_EQ(app.agent_runs.front().diagnostic_code,
	              std::string("wall_clock_deadline_exceeded"));
	UAM_ASSERT_EQ(app.agent_runs.front().result_excerpt.size(),
	              static_cast<std::size_t>(16U * 1024U));
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));

	uam::AgentRunResult first;
	uam::AgentRunResult repeated;
	std::string error;
	UAM_ASSERT(uam::AgentRunScheduler::GetResultForParent(
	    app, run.id, root.id, "", &first, &error));
	UAM_ASSERT(uam::AgentRunScheduler::GetResultForParent(
	    app, run.id, root.id, "", &repeated, &error));
	UAM_ASSERT_EQ(first.delivery_id, run.id);
	UAM_ASSERT_EQ(repeated.delivery_id, first.delivery_id);
	UAM_ASSERT_EQ(repeated.output, first.output);
	UAM_ASSERT(!uam::AgentRunScheduler::GetResultForParent(
	    app, run.id, "another-chat", "", nullptr, &error));

	uam::AppState restarted;
	restarted.agent_runs = uam::AgentRunLedger::LoadAll(app.data_root).runs;
	uam::AgentRunResult durable;
	UAM_ASSERT(uam::AgentRunScheduler::GetResultForParent(
	    restarted, run.id, root.id, "", &durable, &error));
	UAM_ASSERT_EQ(durable.delivery_id, first.delivery_id);
	UAM_ASSERT_EQ(durable.output, first.output);
	UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(app, 3000));
}

UAM_TEST(AgentRunSchedulerReusedSessionStartsNewRunUnlaunched)
{
	uam::AppState app;
	ChatSession transcript;
	transcript.id = "managed-reused-transcript";
	transcript.agent_run_id = "previous-run";
	app.chats = {transcript};
	uam::AcpSessionState& session = uam::acp_detail::EnsureAcpSessionForChat(app, app.chats.front());
	session.managed_launch_attempted = true;
	UAM_ASSERT(&uam::acp_detail::EnsureAcpSessionForChat(app, app.chats.front()) == &session);
	UAM_ASSERT(session.managed_launch_attempted); // Same run keeps its launch record.
	app.chats.front().agent_run_id = "next-run";
	UAM_ASSERT(&uam::acp_detail::EnsureAcpSessionForChat(app, app.chats.front()) == &session);
	UAM_ASSERT_EQ(session.managed_agent_run_id, std::string("next-run"));
	UAM_ASSERT(!session.managed_launch_attempted);
}
UAM_TEST(HtmlViewValidationRejectsOversizedEmptyAndMultilineInput)
{
	UAM_ASSERT(uam::html_view::ValidationError("Chart", "<!doctype html><p>ok</p>").empty());
	UAM_ASSERT_EQ(uam::html_view::ValidationError("", "<p>x</p>"), std::string("HTML view title is required."));
	UAM_ASSERT(!uam::html_view::ValidationError("Two\nlines", "<p>x</p>").empty());
	UAM_ASSERT(!uam::html_view::ValidationError(std::string(121, 't'), "<p>x</p>").empty());
	UAM_ASSERT_EQ(uam::html_view::ValidationError("Chart", "   "), std::string("HTML view document is empty."));
	UAM_ASSERT(!uam::html_view::ValidationError("Chart", std::string("<p>\0</p>", 8)).empty());
	UAM_ASSERT(uam::html_view::ValidationError("Chart", std::string(uam::html_view::kMaxHtmlBytes, 'a')).empty());
	const std::string too_large = uam::html_view::ValidationError("Chart", std::string(uam::html_view::kMaxHtmlBytes + 1, 'a'));
	UAM_ASSERT(too_large.find("the limit is 131072 bytes") != std::string::npos);
	const auto warnings = uam::html_view::Diagnostics("<html><script src=\"https://cdn.example/x.js\"></script><script>fetch('/x')</script></html>");
	UAM_ASSERT_EQ(warnings.size(), std::size_t{2});
	UAM_ASSERT(uam::html_view::Diagnostics("<!doctype html><body><svg></svg></body>").empty());
	const auto webrtc_warnings = uam::html_view::Diagnostics("<!doctype html><script>new RTCPeerConnection({})</script>");
	UAM_ASSERT_EQ(webrtc_warnings.size(), std::size_t{1});
	UAM_ASSERT(webrtc_warnings[0].find("RTCPeerConnection") != std::string::npos);
	const auto frame_warnings = uam::html_view::Diagnostics("<!doctype html><iframe srcdoc=\"<p>x</p>\"></iframe>");
	UAM_ASSERT_EQ(frame_warnings.size(), std::size_t{1});
	UAM_ASSERT(frame_warnings[0].find("only an inline <iframe srcdoc> works") != std::string::npos);
	// Copies opened outside UAM keep network off, with the policy after any doctype.
	const std::string opened = uam::html_view::DocumentWithPolicy("<!DOCTYPE html><p>x</p>");
	UAM_ASSERT(opened.starts_with("<!DOCTYPE html><meta charset=\"utf-8\"><meta http-equiv=\"Content-Security-Policy\""));
	UAM_ASSERT(opened.find("connect-src 'none'") != std::string::npos);
	UAM_ASSERT_EQ(uam::html_view::FileName(" Q3: sales/costs? "), std::string("Q3- sales-costs-.html"));
	// A doctype later in the document, or hidden in a comment, must not let earlier script run before the policy.
	for (const std::string payload : {"<script>fetch('https://x')</script><!doctype html>", "<!--<!doctype html>--><script>fetch('https://x')</script>"})
		UAM_ASSERT(uam::html_view::DocumentWithPolicy(payload).starts_with("<meta charset=\"utf-8\"><meta http-equiv=\"Content-Security-Policy\""));
	UAM_ASSERT(uam::html_view::DocumentWithPolicy("  \n<!doctype html><p>x</p>").starts_with("  \n<!doctype html><meta charset=\"utf-8\"><meta http-equiv="));
	// A leading UTF-8 byte order mark does not stop the doctype staying first.
	UAM_ASSERT(uam::html_view::DocumentWithPolicy("\xEF\xBB\xBF<!doctype html><p>x</p>").starts_with("\xEF\xBB\xBF<!doctype html><meta charset="));
	UAM_ASSERT(uam::html_view::DocumentWithPolicy("<!doctype html").starts_with("<meta charset=\"utf-8\"><meta http-equiv="));
	// Titles stay on one line; saved names avoid Windows device names.
	for (const std::string title : {"A\x7F" "B", "A\xE2\x80\xA8" "B", "A\xE2\x80\xA9" "B"})
		UAM_ASSERT_EQ(uam::html_view::ValidationError(title, "<p>x</p>"), std::string("HTML view title must be a single line of text."));
	UAM_ASSERT(uam::html_view::ValidationError("Caf\xC3\xA9 \xE2\x80\x94 chart", "<p>x</p>").empty());
	for (const std::string reserved : {"NUL", "con", "Aux.txt", "prn.tar.gz", "COM1", "lpt9", "Con .x"})
		UAM_ASSERT(uam::html_view::FileName(reserved).starts_with("_"));
	for (const std::string ordinary : {"Console", "COM0", "COM10", "nullable", "LPT"})
		UAM_ASSERT(!uam::html_view::FileName(ordinary).starts_with("_"));
	UAM_ASSERT_EQ(uam::html_view::FileName("nul"), std::string("_nul.html"));
}

UAM_TEST(HtmlViewOpenedCopyFolderRefusesLinksAndExpiresOldCopies)
{
	TempDir temp("uam-html-view-copies");
	const std::filesystem::path folder = temp.root / "uam-html-views";
	UAM_ASSERT(uam::html_view::PrepareOpenedCopyFolder(folder));
	UAM_ASSERT(uam::io::WriteTextFile(folder / "view-old.html", "old"));
	UAM_ASSERT(uam::io::WriteTextFile(folder / "view-new.html", "new"));
	UAM_ASSERT(uam::io::WriteTextFile(folder / "notes.html", "keep"));
	const auto now = std::filesystem::file_time_type::clock::now();
	std::filesystem::last_write_time(folder / "view-old.html", now - std::chrono::hours(25));
	std::filesystem::last_write_time(folder / "notes.html", now - std::chrono::hours(25));
	UAM_ASSERT(uam::html_view::PrepareOpenedCopyFolder(folder, now));
	UAM_ASSERT(!std::filesystem::exists(folder / "view-old.html"));
	UAM_ASSERT(std::filesystem::exists(folder / "view-new.html"));
	UAM_ASSERT(std::filesystem::exists(folder / "notes.html"));
	// A planted link or file in place of the folder is refused.
	const std::filesystem::path elsewhere = temp.root / "elsewhere";
	std::filesystem::create_directories(elsewhere);
	const std::filesystem::path linked = temp.root / "linked-views";
	std::error_code link_error;
	std::filesystem::create_directory_symlink(elsewhere, linked, link_error);
	if (!link_error) UAM_ASSERT(!uam::html_view::PrepareOpenedCopyFolder(linked));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "plain-file", "x"));
	UAM_ASSERT(!uam::html_view::PrepareOpenedCopyFolder(temp.root / "plain-file"));
}

UAM_TEST(ConsoleMessagesAreQuotedOnlyForUamsOwnInterface)
{
	for (const std::string own : {"uam://app/assets/index-1a2b.js", "uam://app/index.html", "file:///Applications/UAM/UI-V2/dist/assets/index.js"})
		UAM_ASSERT(uam::cef::IsUamInterfaceScript(own));
	for (const std::string page : {"uam://app/html-view-frame.html", "uam://app/html-view-frame.html?1#x", "about:srcdoc", "data:text/html,x", "https://example.com/a.js", ""})
		UAM_ASSERT(!uam::cef::IsUamInterfaceScript(page));
}

UAM_TEST(UiNavigationAllowsTheFrameHostOnlyInSubframesAndNeverOpensSubframeUrls)
{
	using uam::cef::NavigationDecision;
	const std::string index(uam::cef::kUamUiIndexUrl);
	const std::string frame_host(uam::cef::kHtmlViewFrameUrl);
	const auto decide = [&](bool main, const std::string& url) { return uam::cef::DecideNavigation(main, url, index); };
	UAM_ASSERT(decide(true, index) == NavigationDecision::Allow);
	UAM_ASSERT(decide(true, index + "#/chat") == NavigationDecision::Allow);
	UAM_ASSERT(decide(true, frame_host) == NavigationDecision::Cancel);
	UAM_ASSERT(decide(false, frame_host) == NavigationDecision::Allow);
	UAM_ASSERT(decide(false, frame_host + "?x#y") == NavigationDecision::Allow);
	UAM_ASSERT(decide(false, index) == NavigationDecision::Cancel);
	for (const std::string other : {"uam://app/assets/index.js", "uam://app/", "uam://app/html-view-frame.html/x", "uam://app/HTML-VIEW-FRAME.html", "about:blank", "file:///tmp/x.html"})
	{
		UAM_ASSERT(decide(true, other) == NavigationDecision::Cancel);
		UAM_ASSERT(decide(false, other) == NavigationDecision::Cancel);
	}
	for (const std::string external : {"https://example.test/", "http://example.test/", "mailto:a@example.test", "tel:123"})
	{
		UAM_ASSERT(decide(true, external) == NavigationDecision::CancelAndOpenExternally);
		UAM_ASSERT(decide(false, external) == NavigationDecision::Cancel);
	}
}

UAM_TEST(HtmlViewProbeNavigationAllowsOnlyThePageHostInTheHiddenBrowser)
{
	using uam::cef::NavigationDecision;
	const std::string probe(uam::cef::kHtmlViewProbeUrl);
	const std::string frame_host(uam::cef::kHtmlViewFrameUrl);
	const auto decide = [&](bool main, const std::string& url) { return uam::cef::DecideNavigation(main, url, probe); };
	UAM_ASSERT(decide(true, probe) == NavigationDecision::Allow);
	UAM_ASSERT(decide(false, frame_host) == NavigationDecision::Allow);
	UAM_ASSERT(decide(true, frame_host) != NavigationDecision::Allow);
	for (const std::string blocked : {std::string(uam::cef::kUamUiIndexUrl), probe + "/x", std::string("https://example.test/"), std::string("file:///etc/hosts"), std::string("about:blank"), std::string("data:text/html,x")})
	{
		UAM_ASSERT(decide(true, blocked) != NavigationDecision::Allow);
		UAM_ASSERT(decide(false, blocked) != NavigationDecision::Allow);
	}
}

namespace
{
	/// Stands in for the hidden browser: the test ends each check by hand.
	struct RecordingRenderChecker final : uam::html_view::RenderChecker
	{
		struct Check { std::string owner; std::string html; uam::html_view::RenderCheckDone done; };
		std::vector<Check> started;
		std::vector<std::string> cancelled;
		void Start(std::string owner, std::string html, uam::html_view::RenderCheckDone done) override { started.push_back({std::move(owner), std::move(html), std::move(done)}); }
		void Cancel(std::string_view owner) override { cancelled.emplace_back(owner); }
		bool Idle() const override { return started.empty(); }
	};

	struct HtmlViewControlFixture
	{
		TempDir temp{"uam-control-html-runtime"};
		uam::AppState app;
		uam::AcpSessionState* session = nullptr;
		std::shared_ptr<RecordingRenderChecker> checker = std::make_shared<RecordingRenderChecker>();
		std::string capability;
		std::filesystem::path directory;

		HtmlViewControlFixture()
		{
			app.data_root = temp.root;
			ChatSession chat = ChatDomainService().CreateNewChat("", "claude-cli");
			chat.id = "chat-html-runtime";
			chat.uam_control_enabled = true;
			chat.execution_host_id = "local";
			Message user;
			user.role = MessageRole::User;
			user.content = "Chart the results.";
			chat.messages.push_back(user);
			app.chats.push_back(std::move(chat));
			auto owned_session = std::make_unique<uam::AcpSessionState>();
			owned_session->chat_id = "chat-html-runtime";
			owned_session->provider_id = "claude-cli";
			owned_session->running = true;
			owned_session->processing = true;
			owned_session->turn_user_message_index = 0;
			session = owned_session.get();
			app.acp_sessions.push_back(std::move(owned_session));
			std::string error;
			UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
			nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
			UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, *session, app.chats.front(), "session/new", setup, &error));
			capability = app.uam_control_capabilities.front().id;
			directory = app.uam_control_capabilities.front().directory;
			app.html_view_render_checker = checker;
		}

		nlohmann::json Call(const std::string& id, const std::string& method, const std::string& html)
		{
			return uam::UamControlService::HandleRequestForTests(app, capability, {{"requestId", id}, {"method", method}, {"arguments", {{"title", "Results"}, {"html", html}}}}, uam::time::SystemEpochMillisecondsNow());
		}

		nlohmann::json Reply(const std::string& id) const
		{
			std::string text;
			UAM_ASSERT(uam::io::TryReadTextFile(directory / "responses" / (id + ".json"), text));
			return nlohmann::json::parse(text);
		}
	};
}

UAM_TEST(UamToolsPauseWithoutUserActivityAndResumeWithIt)
{
	HtmlViewControlFixture fixture;
	auto& capability = fixture.app.uam_control_capabilities.front();
	const auto file = [&](const std::string& id, const std::string& method, nlohmann::json arguments)
	{
		const nlohmann::json request{{"requestId", id}, {"method", method}, {"arguments", std::move(arguments)}};
		UAM_ASSERT(uam::io::WriteTextFile(fixture.directory / "requests" / (id + ".json"),
		    uam::UamControlService::SignRequestForTests(request, capability.request_key).dump()));
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	};
	const auto near_full_lifetime = [&] { return capability.expires_at_epoch_ms > uam::time::SystemEpochMillisecondsNow() + 23LL * 60 * 60 * 1000; };
	file("connect", "_mcp_initialized", {{"connectionId", "connection-a"}});
	UAM_ASSERT(fixture.Reply("connect").value("ok", false));

	// An agent's own calls never extend its access.
	const std::int64_t soon = uam::time::SystemEpochMillisecondsNow() + 60000;
	capability.expires_at_epoch_ms = soon;
	file("agent-call", "goal_get", nlohmann::json::object());
	UAM_ASSERT_EQ(capability.expires_at_epoch_ms, soon);

	// The connection outlives its access, so a late call learns how to resume instead of finding nothing to talk to.
	capability.expires_at_epoch_ms = 1;
	file("late", "goal_get", nlohmann::json::object());
	UAM_ASSERT_EQ(fixture.app.uam_control_capabilities.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.session->uam_control_capability_id, fixture.capability);
	const nlohmann::json late = fixture.Reply("late");
	UAM_ASSERT(!late.value("ok", true));
	UAM_ASSERT(late.value("error", "").find("Ask the user to send a message in this chat") != std::string::npos);
	file("beat", "_mcp_heartbeat", {{"connectionId", "connection-a"}});
	UAM_ASSERT(fixture.Reply("beat").value("ok", false));
	UAM_ASSERT_EQ(capability.expires_at_epoch_ms, std::int64_t{1});

	// Another chat's activity changes nothing; this chat's does, for it and for a subagent it started.
	uam::UamControlService::RenewForUserActivity(fixture.app, "another-chat");
	uam::UamControlService::RenewForUserActivity(fixture.app, "");
	UAM_ASSERT_EQ(capability.expires_at_epoch_ms, std::int64_t{1});
	uam::UamControlService::RenewForUserActivity(fixture.app, "chat-html-runtime");
	UAM_ASSERT(near_full_lifetime());
	file("resumed", "goal_get", nlohmann::json::object());
	// A read-only tool replies once a background save has made its audit record durable.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (!std::filesystem::exists(fixture.directory / "responses" / "resumed.json") && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	UAM_ASSERT(fixture.Reply("resumed").value("ok", false));
	capability.chat_id = "parent-chat";
	capability.expires_at_epoch_ms = 1;
	uam::UamControlService::RenewForUserActivity(fixture.app, "parent-chat");
	UAM_ASSERT(near_full_lifetime());

	// With no live owner the connection still ends, and activity cannot bring it back.
	capability.chat_id = "chat-html-runtime";
	fixture.session->running = false;
	capability.expires_at_epoch_ms = 1;
	uam::UamControlService::RenewForUserActivity(fixture.app, "chat-html-runtime");
	UAM_ASSERT_EQ(capability.expires_at_epoch_ms, std::int64_t{1});
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(fixture.app.uam_control_capabilities.empty());
	UAM_ASSERT(!std::filesystem::exists(fixture.directory));
}

UAM_TEST(UamQuestionStaysAnswerableAfterItsToolsPause)
{
	HtmlViewControlFixture fixture;
	const nlohmann::json asked = uam::UamControlService::HandleRequestForTests(fixture.app, fixture.capability,
	    {{"requestId", "question"}, {"method", "user_question"}, {"arguments", {{"question", "Which one?"}, {"options", nlohmann::json::array({"First", "Second"})}}}},
	    uam::time::SystemEpochMillisecondsNow());
	UAM_ASSERT(asked.value("pendingApproval", false));
	fixture.app.uam_control_capabilities.front().expires_at_epoch_ms = 1;
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	const auto card = uam::UamControlService::PendingApprovalForChat(fixture.app, "chat-html-runtime");
	UAM_ASSERT(card.has_value());
	// The bridge renews first, because answering is the user's own activity.
	uam::UamControlService::RenewForUserActivity(fixture.app, "chat-html-runtime");
	std::string error;
	UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "chat-html-runtime", card->request_id_json, {{"userQuestion", {"Second"}}}, &error));
	UAM_ASSERT(fixture.Reply("question").value("ok", false));
}

UAM_TEST(HtmlViewToolsTellAgentsThatPagesAreCheckedAndShownStraightAway)
{
	for (const nlohmann::json& tool : uam::UamControlService::ToolDefinitionsForTests())
	{
		const std::string name = tool.value("name", ""), description = tool.value("description", "");
		if (name != "html_view_preview" && name != "html_view_publish") continue;
		UAM_ASSERT(description.find("runs once in a hidden sandbox") != std::string::npos);
		UAM_ASSERT(description.find("not_run") == std::string::npos);
		UAM_ASSERT(description.find("chooses Run") == std::string::npos);
	}
}

UAM_TEST(HtmlViewPublishReturnsThrownPageErrorsThroughTheToolResult)
{
	HtmlViewControlFixture fixture;
	const std::string html = "<!doctype html><script>throw new Error('boom')</script>";
	const nlohmann::json pending = fixture.Call("publish-error", "html_view_publish", html);
	UAM_ASSERT(pending.value("pendingRenderCheck", false));
	UAM_ASSERT_EQ(fixture.checker->started.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.checker->started.front().owner, fixture.capability);
	UAM_ASSERT_EQ(fixture.checker->started.front().html, html);
	// The card is already saved while the check runs.
	UAM_ASSERT_EQ(fixture.app.chats.front().messages.back().blocks.front().type, std::string("html_view"));
	uam::html_view::RenderCheckResult check;
	check.status = uam::html_view::RenderCheckStatus::Completed;
	uam::html_view::AddRenderCheckError(check, "Uncaught Error: boom", 3);
	fixture.checker->started.front().done(std::move(check));
	const nlohmann::json reply = fixture.Reply("publish-error");
	UAM_ASSERT(reply.value("ok", false));
	UAM_ASSERT(reply["result"].value("published", false));
	const nlohmann::json runtime = reply["result"]["runtimeCheck"];
	UAM_ASSERT(runtime.value("completed", false));
	UAM_ASSERT_EQ(runtime["errors"].size(), std::size_t{1});
	UAM_ASSERT_EQ(runtime["errors"][0].value("message", ""), std::string("Uncaught Error: boom"));
	UAM_ASSERT_EQ(runtime["errors"][0].value("line", 0), 3);
	UAM_ASSERT(runtime.value("summary", "").find("1 runtime error.") != std::string::npos);
}

UAM_TEST(HtmlViewPublishReportsNoErrorsForACleanPage)
{
	HtmlViewControlFixture fixture;
	UAM_ASSERT(fixture.Call("publish-clean", "html_view_publish", "<!doctype html><p>ok</p>").value("pendingRenderCheck", false));
	uam::html_view::RenderCheckResult check;
	check.status = uam::html_view::RenderCheckStatus::Completed;
	fixture.checker->started.front().done(std::move(check));
	const nlohmann::json runtime = fixture.Reply("publish-clean")["result"]["runtimeCheck"];
	UAM_ASSERT(runtime.value("completed", false));
	UAM_ASSERT(runtime["errors"].empty());
	UAM_ASSERT(runtime.value("summary", "").find("no runtime errors") != std::string::npos);
}

UAM_TEST(HtmlViewPublishSurvivesATimeoutAndSaysTheCheckDidNotComplete)
{
	HtmlViewControlFixture fixture;
	UAM_ASSERT(fixture.Call("publish-hung", "html_view_publish", "<script>while(true){}</script>").value("pendingRenderCheck", false));
	uam::html_view::RenderCheckResult check;
	check.status = uam::html_view::RenderCheckStatus::TimedOut;
	fixture.checker->started.front().done(std::move(check));
	const nlohmann::json reply = fixture.Reply("publish-hung");
	UAM_ASSERT(reply.value("ok", false));
	UAM_ASSERT(reply["result"].value("published", false));
	UAM_ASSERT_EQ(reply["result"]["runtimeCheck"].value("status", ""), std::string("timed_out"));
	UAM_ASSERT(!reply["result"]["runtimeCheck"].value("completed", true));
	UAM_ASSERT(reply["result"]["runtimeCheck"].value("summary", "").starts_with("The runtime check did not complete: the page did not finish within 5 seconds"));
}

UAM_TEST(HtmlViewPreviewChecksPublishablePagesAndSkipsRejectedOnes)
{
	HtmlViewControlFixture fixture;
	UAM_ASSERT(fixture.Call("preview-good", "html_view_preview", "<p>x</p>").value("pendingRenderCheck", false));
	const nlohmann::json rejected = fixture.Call("preview-bad", "html_view_preview", "   ");
	UAM_ASSERT(rejected.value("ok", false));
	UAM_ASSERT(!rejected["result"].value("publishable", true));
	UAM_ASSERT(!rejected["result"].contains("runtimeCheck"));
	UAM_ASSERT_EQ(fixture.checker->started.size(), std::size_t{1}); // A page that cannot be published is never rendered.
	UAM_ASSERT_EQ(fixture.app.chats.front().messages.size(), std::size_t{1}); // Preview publishes nothing.
}

UAM_TEST(HtmlViewRenderChecksEndWithTheirTurnCapabilityAndTheApp)
{
	HtmlViewControlFixture fixture;
	UAM_ASSERT(uam::UamControlService::DeclinePendingApprovalForSession(fixture.app, *fixture.session, "cancelled") == false);
	UAM_ASSERT_EQ(fixture.checker->cancelled, std::vector<std::string>({fixture.capability}));
	fixture.checker->cancelled.clear();
	uam::UamControlService::RevokeForSession(fixture.app, *fixture.session);
	UAM_ASSERT_EQ(fixture.checker->cancelled, std::vector<std::string>({fixture.capability}));
	fixture.checker->cancelled.clear();
	uam::UamControlService::Shutdown(fixture.app);
	UAM_ASSERT_EQ(fixture.checker->cancelled, std::vector<std::string>({std::string()}));
}

UAM_TEST(HtmlViewRenderCheckReplyStaysInsideTheResponseLimit)
{
	uam::html_view::RenderCheckResult check;
	check.status = uam::html_view::RenderCheckStatus::Completed;
	// Worst case for JSON growth: quotes and control bytes, cut inside a multi-byte character.
	const std::string hostile = std::string(uam::html_view::kMaxRenderCheckErrorBytes - 1, '"') + "\xE2\x82\xAC" + std::string(4096, '\x01');
	for (int index = 0; index < 25; ++index) uam::html_view::AddRenderCheckError(check, hostile, index);
	const nlohmann::json json = uam::html_view::RenderCheckJson(check);
	UAM_ASSERT_EQ(json["errors"].size(), uam::html_view::kMaxRenderCheckErrors);
	UAM_ASSERT_EQ(json.value("omittedErrors", std::size_t{0}), std::size_t{5});
	UAM_ASSERT_EQ(json["errors"][0].value("message", "").size(), uam::html_view::kMaxRenderCheckErrorBytes - 1); // Never a partial character.
	UAM_ASSERT(json.value("summary", "").find("25 runtime errors.") != std::string::npos);
	UAM_ASSERT(json.dump().size() < 64U * 1024U); // A strict dump also throws on invalid UTF-8.
	uam::html_view::RenderCheckResult controls;
	uam::html_view::AddRenderCheckError(controls, std::string(100, '\x01') + "x\ny", 0);
	UAM_ASSERT(uam::html_view::RenderCheckJson(controls)["errors"][0].value("message", "").find('\x01') == std::string::npos);
}

UAM_TEST(HtmlViewFrameHostIsIsolatedFromTheUiBridge)
{
	// The frame host gets a no-network policy; the app may frame only that host page.
	const std::string frame_policy = uam::cef::ContentSecurityPolicyForUiResource(uam::cef::kHtmlViewFrameResource);
	UAM_ASSERT_EQ(frame_policy, std::string(uam::html_view::kContentSecurityPolicy));
	for (const std::string_view directive : {"default-src 'none'", "connect-src 'none'", "img-src data: blob:", "frame-src 'none'", "form-action 'none'"})
		UAM_ASSERT(frame_policy.find(directive) != std::string::npos);
	UAM_ASSERT(frame_policy.find("'self'") == std::string::npos);
	UAM_ASSERT(frame_policy.find("http") == std::string::npos);
	UAM_ASSERT_EQ(uam::cef::ContentSecurityPolicyForUiResource("index.html"), std::string(uam::cef::kContentSecurityPolicy));
	UAM_ASSERT(std::string_view(uam::cef::kContentSecurityPolicy).find("frame-src uam://app/html-view-frame.html") != std::string_view::npos);
	UAM_ASSERT(std::string_view(uam::cef::kContentSecurityPolicy).find("'unsafe-inline'; img") != std::string_view::npos); // style only
	UAM_ASSERT(std::string_view(uam::cef::kContentSecurityPolicy).find("script-src 'self';") != std::string_view::npos);
	// The renderer bridge never binds in a subframe, even one that navigated to the UI index.
	const std::string index(uam::cef::kUamUiIndexUrl);
	UAM_ASSERT(uam::cef::ShouldBindUiBridge(true, index, index));
	UAM_ASSERT(!uam::cef::ShouldBindUiBridge(false, index, index));
	UAM_ASSERT(!uam::cef::ShouldBindUiBridge(true, "uam://app/html-view-frame.html", index));
	UAM_ASSERT(!uam::cef::ShouldBindUiBridge(false, "about:srcdoc", index));
}

UAM_TEST(HtmlViewToolsReachEveryProviderLocallyAndOverSsh)
{
	// Every structured provider gets the same UAM tool connection, so each can publish a view on this computer and over SSH.
	for (const char* provider_id : uam::provider_ids::kAllCliProviderIds)
		for (const std::string host_id : {"local", "ssh-build"})
		{
			TempDir temp("uam-control-html-view-provider");
			uam::AppState app;
			app.data_root = temp.root;
			ExecutionHost remote;
			remote.id = "ssh-build";
			remote.transport = "ssh";
			remote.ssh_alias = "build";
			app.settings.execution_hosts.push_back(remote);
			ChatSession chat = ChatDomainService().CreateNewChat("", provider_id);
			chat.id = "chat-html-view-provider";
			chat.uam_control_enabled = true;
			chat.execution_host_id = host_id;
			Message user;
			user.role = MessageRole::User;
			user.content = "Chart the results.";
			chat.messages.push_back(user);
			app.chats.push_back(std::move(chat));
			auto owned_session = std::make_unique<uam::AcpSessionState>();
			owned_session->chat_id = "chat-html-view-provider";
			owned_session->provider_id = provider_id;
			owned_session->running = true;
			owned_session->processing = true;
			owned_session->turn_user_message_index = 0;
			uam::AcpSessionState* session = owned_session.get();
			app.acp_sessions.push_back(std::move(owned_session));
			std::string error;
			UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
			nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
			UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, *session, app.chats.front(), "session/new", setup, &error));
			UAM_ASSERT(std::ranges::any_of(setup["params"]["mcpServers"], [](const nlohmann::json& server) { return server.value("name", "") == "uam-control"; }));
			for (const std::string tool : {"html_view_preview", "html_view_publish"})
				UAM_ASSERT(uam::UamControlService::HiddenToolsForTests(setup["params"]["mcpServers"].back()).find(tool) == std::string::npos);
			const std::string capability = app.uam_control_capabilities.front().id;
			const nlohmann::json published = uam::UamControlService::HandleRequestForTests(app, capability,
			    {{"requestId", "publish"}, {"method", "html_view_publish"}, {"arguments", {{"title", "Results"}, {"html", "<!doctype html><p>ok</p>"}}}},
			    uam::time::SystemEpochMillisecondsNow());
			UAM_ASSERT(published.value("ok", false));
			UAM_ASSERT_EQ(app.chats.front().messages.back().blocks.front().type, std::string("html_view"));
			uam::UamControlService::Shutdown(app);
		}
}

UAM_TEST(HtmlViewPublishAddsAPersistentBlockToTheLiveTurn)
{
	TempDir temp("uam-control-html-view");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", "claude-cli");
	chat.id = "chat-html-view";
	chat.uam_control_enabled = true;
	chat.execution_host_id = "local";
	Message user;
	user.role = MessageRole::User;
	user.content = "Chart the results.";
	chat.messages.push_back(user);
	app.chats.push_back(std::move(chat));
	auto owned_session = std::make_unique<uam::AcpSessionState>();
	owned_session->chat_id = "chat-html-view";
	owned_session->provider_id = "claude-cli";
	owned_session->running = true;
	owned_session->turn_user_message_index = 0;
	uam::AcpSessionState* session = owned_session.get();
	app.acp_sessions.push_back(std::move(owned_session));
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, *session, app.chats.front(), "session/new", setup, &error));
	const std::string capability = app.uam_control_capabilities.front().id;
	const int64_t now = uam::time::SystemEpochMillisecondsNow();
	const auto call = [&](const std::string& id, const std::string& method, nlohmann::json arguments) {
		return uam::UamControlService::HandleRequestForTests(app, capability, {{"requestId", id}, {"method", method}, {"arguments", std::move(arguments)}}, now);
	};
	const nlohmann::json tools = uam::UamControlService::ToolDefinitionsForTests();
	for (const std::string name : {"html_view_preview", "html_view_publish"})
	{
		const auto tool = std::ranges::find(tools, name, [](const nlohmann::json& value) { return value.value("name", ""); });
		UAM_ASSERT(tool != tools.end());
		UAM_ASSERT((*tool)["inputSchema"]["required"] == nlohmann::json::array({"title", "html"}));
		UAM_ASSERT(!(*tool)["inputSchema"].value("additionalProperties", true));
	}
	const std::string html = "<!doctype html><body><h1>Results</h1><script>document.body.dataset.ready = '1'</script></body>";

	// Preview reports problems without publishing anything.
	const nlohmann::json preview = call("preview-1", "html_view_preview", {{"title", "Results"}, {"html", "<img src=\"https://x/y.png\">"}});
	UAM_ASSERT(preview.value("ok", false));
	UAM_ASSERT(preview["result"].value("publishable", false));
	UAM_ASSERT_EQ(preview["result"]["warnings"].size(), std::size_t{2});
	const nlohmann::json preview_large = call("preview-2", "html_view_preview", {{"title", "Results"}, {"html", std::string(uam::html_view::kMaxHtmlBytes + 1, 'a')}});
	UAM_ASSERT(!preview_large["result"].value("publishable", true));
	UAM_ASSERT_EQ(preview_large["result"]["errors"].size(), std::size_t{1});

	// Outside a turn and with bad input the request is rejected with a clear reason and no block.
	UAM_ASSERT_EQ(call("idle", "html_view_publish", {{"title", "Results"}, {"html", html}}).value("error", ""),
	              std::string("HTML views can only be published during an active turn."));
	session->processing = true;
	const nlohmann::json oversized = call("oversized", "html_view_publish", {{"title", "Results"}, {"html", std::string(uam::html_view::kMaxHtmlBytes + 1, 'a')}});
	UAM_ASSERT(!oversized.value("ok", true));
	UAM_ASSERT(oversized.value("error", "").find("the limit is 131072 bytes") != std::string::npos);
	UAM_ASSERT(!call("extra", "html_view_publish", {{"title", "Results"}, {"html", html}, {"height", "900"}}).value("ok", true));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{1});

	const nlohmann::json published = call("publish-1", "html_view_publish", {{"title", " Results "}, {"html", html}});
	UAM_ASSERT(published.value("ok", false));
	UAM_ASSERT(!published["result"]["runtimeCheck"].value("completed", true)); // No renderer here, and the publish still succeeds.
	UAM_ASSERT(published["result"]["runtimeCheck"].value("summary", "").starts_with("The runtime check did not complete"));
	const std::string view_id = published["result"].value("viewId", "");
	UAM_ASSERT(view_id.starts_with("html-view:"));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{2});
	const Message& assistant = app.chats.front().messages.back();
	UAM_ASSERT(assistant.role == MessageRole::Assistant);
	UAM_ASSERT_EQ(assistant.blocks.size(), std::size_t{1});
	UAM_ASSERT_EQ(assistant.blocks.front().type, std::string("html_view"));
	UAM_ASSERT_EQ(assistant.blocks.front().title, std::string("Results"));
	UAM_ASSERT_EQ(assistant.blocks.front().text, html);
	UAM_ASSERT_EQ(assistant.blocks.front().request_id_json, view_id);

	// Later streamed text re-syncs blocks from turn events without dropping the view.
	uam::acp_detail::AppendAssistantChunk(app.chats.front(), *session, "Here is the chart.");
	UAM_ASSERT_EQ(app.chats.front().messages.back().blocks.size(), std::size_t{2});
	UAM_ASSERT_EQ(app.chats.front().messages.back().blocks.front().type, std::string("html_view"));
	UAM_ASSERT_EQ(app.chats.front().messages.back().blocks.back().type, std::string("assistant_text"));

	// The block persists and reloads with its title, and restores into a resumed turn.
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(app.data_root, "chat-html-view");
	UAM_ASSERT(loaded.has_value());
	const MessageBlock& saved = loaded->messages.back().blocks.front();
	UAM_ASSERT_EQ(saved.type, std::string("html_view"));
	UAM_ASSERT_EQ(saved.title, std::string("Results"));
	UAM_ASSERT_EQ(saved.text, html);
	UAM_ASSERT_EQ(saved.request_id_json, view_id);
	uam::AcpSessionState restored;
	uam::acp_detail::RestoreTurnEventsFromMessageBlocks(restored, loaded->messages.back());
	const std::vector<MessageBlock> round_trip = uam::acp_detail::MessageBlocksFromTurnEvents(restored);
	UAM_ASSERT(round_trip == loaded->messages.back().blocks);

	// One turn may publish at most kMaxViewsPerTurn views; a rejected request changes nothing.
	for (std::size_t index = 2; index <= uam::html_view::kMaxViewsPerTurn; ++index)
		UAM_ASSERT(call("publish-" + std::to_string(index), "html_view_publish", {{"title", "Results"}, {"html", html}}).value("ok", false));
	const std::vector<MessageBlock> capped_blocks = app.chats.front().messages.back().blocks;
	const std::size_t capped_events = session->turn_events.size();
	const nlohmann::json over_cap = call("publish-over", "html_view_publish", {{"title", "Results"}, {"html", html}});
	UAM_ASSERT(!over_cap.value("ok", true));
	UAM_ASSERT(over_cap.value("error", "").find("already has 8 HTML views, the limit per turn") != std::string::npos);
	UAM_ASSERT(app.chats.front().messages.back().blocks == capped_blocks);
	UAM_ASSERT_EQ(session->turn_events.size(), capped_events);

	// A CLI View session has no structured transcript: the request is refused.
	auto terminal = std::make_unique<uam::CliTerminalState>();
	terminal->running = true;
	terminal->uam_control_session = std::make_shared<uam::AcpSessionState>();
	terminal->uam_control_session->chat_id = "chat-html-view";
	terminal->uam_control_session->provider_id = "claude-cli";
	terminal->uam_control_session->uam_control_capability_id = capability;
	app.cli_terminals.push_back(std::move(terminal));
	app.acp_sessions.front()->uam_control_capability_id = "other";
	UAM_ASSERT(call("terminal", "html_view_publish", {{"title", "Results"}, {"html", html}}).value("error", "").find("CLI View") != std::string::npos);
	uam::UamControlService::Shutdown(app);
}
