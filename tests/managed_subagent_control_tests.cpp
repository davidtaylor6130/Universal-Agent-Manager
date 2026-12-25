#include "test_harness.h"
#include "cef/state_serializer.h"
#include "app/managed_subagent_control_service.h"
#include "common/runtime/acp/acp_session_internal.h"
#include <future>

using namespace uam_test;

namespace
{
	struct ManagedControlFixture
	{
		TempDir temp{"uam-managed-control"};
		uam::AppState app;

		ManagedControlFixture()
		{
			app.data_root = temp.root / "data";
			ChatSession root;
			root.id = "root";
			root.created_at = "2026-10-16 10:00:00";
			app.chats.push_back(root);
			root.id = "other-root";
			root.metadata_incarnation = std::make_shared<const std::uint8_t>(0);
			app.chats.push_back(root);
		}

		std::string Add(std::string root = "root", std::string parent = {}, std::string status = "queued")
		{
			AgentRun run;
			run.id = uam::AgentRunLedger::NewRunId();
			run.root_chat_id = std::move(root);
			run.parent_run_id = std::move(parent);
			run.transcript_chat_id = "transcript-" + run.id;
			run.agent_id = "worker";
			run.provider_id = "codex-cli";
			run.model_id = "actual-child-model";
			run.execution_capability = "uam-prompt-injected";
			run.definition_snapshot = "PRIVATE-DEFINITION";
			run.task = "Review the sidebar diff.\nPRIVATE-PROMPT";
			run.effective_workspace_access = "read";
			run.status = std::move(status);
			run.depth = run.parent_run_id.empty() ? 1 : 2;
			run.created_at = "2026-10-16 10:01:00";
			run.updated_at = run.created_at;
			if (run.status != "queued")
			{
				run.started_at = "2026-10-16 10:02:00";
				run.started_at_epoch_ms = 1792141320000LL;
				run.deadline_at_epoch_ms = run.started_at_epoch_ms + 1800000;
			}
			if (run.status == "completed" || run.status == "failed" || run.status == "interrupted" || run.status == "cancelled")
				run.finished_at = "2026-10-16 10:03:00";
			ChatSession transcript;
			transcript.id = run.transcript_chat_id;
			transcript.agent_run_id = run.id;
			transcript.created_at = run.created_at;
			transcript.provider_id = run.provider_id;
			transcript.model_id = run.model_id;
			transcript.execution_host_id = "actual-child-host";
			app.chats.push_back(transcript);
			app.agent_runs.push_back(run);
			if (run.status == "queued") app.queued_agent_run_ids.push_back(run.id);
			UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
			return run.id;
		}

		uam::ManagedSubagentPage List(std::string run = {}, std::size_t offset = 0, std::size_t limit = 50)
		{
			uam::ManagedSubagentPage page;
			std::string error;
			UAM_ASSERT(uam::ManagedSubagentControlService::List(app, "root", &page, &error, run, offset, limit));
			return page;
		}

		bool Cancel(const std::string& run, const uam::ManagedSubagentControlScope& scope)
		{
			std::string error;
			return uam::ManagedSubagentControlService::Cancel(app, "root", run, scope, &error);
		}
	};
}

UAM_TEST(ManagedSubagentListProjectsExactLineageAndTimingWithoutPrivatePayloads)
{
	ManagedControlFixture fixture;
	const auto parent = fixture.Add("root", {}, "running");
	const auto child = fixture.Add("root", parent, "completed");
	fixture.Add("other-root");
	const auto page = fixture.List();
	UAM_ASSERT_EQ(page.total_count, std::size_t{2});
	const auto json = uam::ManagedSubagentControlService::ToJson(page);
	const auto row = std::ranges::find_if(json.at("runs"), [&](const auto& item) { return item.at("runId") == child; });
	UAM_ASSERT(row != json.at("runs").end());
	UAM_ASSERT_EQ(row->at("parentRunId"), nlohmann::json(parent));
	UAM_ASSERT_EQ(row->at("agentId"), nlohmann::json("worker"));
	UAM_ASSERT_EQ(row->at("providerId"), nlohmann::json("codex-cli"));
	UAM_ASSERT_EQ(row->at("modelId"), nlohmann::json("actual-child-model"));
	UAM_ASSERT_EQ(row->at("host"), nlohmann::json("actual-child-host"));
	UAM_ASSERT_EQ(row->at("createdAt"), nlohmann::json("2026-10-16 10:01:00"));
	UAM_ASSERT_EQ(row->at("startedAt"), nlohmann::json("2026-10-16 10:02:00"));
	UAM_ASSERT_EQ(row->at("completedAt"), nlohmann::json("2026-10-16 10:03:00"));
	UAM_ASSERT_EQ(row->at("startedAtEpochMs"), nlohmann::json(1792141320000LL));
	UAM_ASSERT(!row->at("canCancel").get<bool>());
	UAM_ASSERT(json.dump().find("PRIVATE-") == std::string::npos);
	UAM_ASSERT(json.dump().find("scope") == std::string::npos);
	UAM_ASSERT_EQ(fixture.List(parent).total_count, std::size_t{2});
}

UAM_TEST(ManagedSubagentListBoundsPagesAndRejectsForeignOrHiddenRoots)
{
	ManagedControlFixture fixture;
	for (int i = 0; i < 4; ++i) fixture.Add();
	const auto foreign = fixture.Add("other-root");
	const auto first = fixture.List({}, 0, 2);
	const auto second = fixture.List({}, 2, 2);
	UAM_ASSERT_EQ(first.runs.size(), std::size_t{2});
	UAM_ASSERT_EQ(first.next_offset, std::optional<std::size_t>{2});
	UAM_ASSERT(!second.next_offset.has_value());
	UAM_ASSERT(first.runs.front().run_id != second.runs.front().run_id);
	const auto empty = fixture.List({}, 4, 2);
	UAM_ASSERT(empty.runs.empty());
	uam::ManagedSubagentPage page;
	std::string error;
	UAM_ASSERT(!uam::ManagedSubagentControlService::List(fixture.app, "root", &page, &error, {}, 0, 0));
	UAM_ASSERT(!uam::ManagedSubagentControlService::List(fixture.app, "root", &page, &error, {}, 0, 101));
	UAM_ASSERT(!uam::ManagedSubagentControlService::List(fixture.app, "root", &page, &error, foreign));
	UAM_ASSERT(!uam::ManagedSubagentControlService::List(fixture.app, fixture.app.agent_runs.front().transcript_chat_id, &page, &error));
	fixture.app.agent_runs.resize(uam::ManagedSubagentControlService::MaxLedgerRuns + 1);
	UAM_ASSERT(!uam::ManagedSubagentControlService::List(fixture.app, "root", &page, &error));
}

UAM_TEST(ManagedSubagentCancelStopsOnlySelectedTreeAndIsTerminalIdempotent)
{
	ManagedControlFixture fixture;
	const auto parent = fixture.Add();
	const auto child = fixture.Add("root", parent);
	const auto sibling = fixture.Add();
	const auto foreign = fixture.Add("other-root");
	const auto page = fixture.List();
	UAM_ASSERT(!fixture.Cancel(foreign, page.scope));
	UAM_ASSERT(fixture.Cancel(parent, page.scope));
	UAM_ASSERT(fixture.Cancel(parent, page.scope));
	UAM_ASSERT_EQ(fixture.app.agent_runs.size(), std::size_t{4});
	UAM_ASSERT_EQ(fixture.app.agent_runs[0].status, std::string("cancelled"));
	UAM_ASSERT_EQ(fixture.app.agent_runs[1].status, std::string("cancelled"));
	UAM_ASSERT_EQ(fixture.app.agent_runs[2].status, std::string("queued"));
	UAM_ASSERT_EQ(fixture.app.agent_runs[3].status, std::string("queued"));
	UAM_ASSERT_EQ(fixture.app.queued_agent_run_ids.size(), std::size_t{2});
	UAM_ASSERT_EQ(fixture.app.queued_agent_run_ids[0], sibling);
	UAM_ASSERT_EQ(fixture.app.queued_agent_run_ids[1], foreign);
	UAM_ASSERT_EQ(uam::AgentRunLedger::LoadAll(fixture.app.data_root).runs.size(), std::size_t{4});
	UAM_ASSERT(fixture.app.acp_sessions.empty());
	(void)child;
}

UAM_TEST(ManagedSubagentCancelRejectsRootRecreationAndLedgerScopeChanges)
{
	ManagedControlFixture fixture;
	const auto run = fixture.Add();
	const auto page = fixture.List();
	const auto incarnation = fixture.app.chats.front().metadata_incarnation;
	fixture.app.chats.front().metadata_incarnation = std::make_shared<const std::uint8_t>(0);
	UAM_ASSERT(!fixture.Cancel(run, page.scope));
	fixture.app.chats.front().metadata_incarnation = incarnation;
	const auto data_root = fixture.app.data_root;
	fixture.app.data_root = fixture.temp.root / "different-ledger";
	UAM_ASSERT(!fixture.Cancel(run, page.scope));
	uam::ManagedSubagentPage stale;
	std::string error;
	UAM_ASSERT(!uam::ManagedSubagentControlService::List(fixture.app, "root", &stale, &error));
	fixture.app.data_root = data_root;
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("queued"));
	UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.empty());
}

UAM_TEST(ManagedSubagentCancelRejectsCrossRootDescendantsBeforeAnyMutation)
{
	ManagedControlFixture fixture;
	const auto run = fixture.Add();
	const auto foreign = fixture.Add("other-root", run);
	const auto page = fixture.List();
	UAM_ASSERT_EQ(page.total_count, std::size_t{1});
	UAM_ASSERT(!page.runs.front().can_cancel);
	UAM_ASSERT(!fixture.Cancel(run, page.scope));
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("queued"));
	UAM_ASSERT_EQ(fixture.app.agent_runs.back().status, std::string("queued"));
	UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.empty());
	(void)foreign;
}

UAM_TEST(ManagedSubagentCancelRejectsReboundTranscriptAndForeignSessionOwnership)
{
	for (int mode = 0; mode < 5; ++mode)
	{
		ManagedControlFixture fixture;
		const auto run = fixture.Add();
		const auto page = fixture.List();
		if (mode == 0) fixture.app.chats.back().agent_run_id = "foreign-run";
		if (mode == 1) fixture.app.agent_runs.back().transcript_chat_id = "other-root";
		if (mode == 2) fixture.app.chats.back().provider_id = "claude-cli";
		if (mode == 3) fixture.app.chats.back().metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		if (mode == 4)
		{
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = fixture.app.agent_runs.back().transcript_chat_id;
			session->managed_agent_run_id = "foreign-run";
			session->processing = true;
			fixture.app.acp_sessions.push_back(std::move(session));
		}
		UAM_ASSERT(!fixture.Cancel(run, page.scope));
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("queued"));
		UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.empty());
		UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{3});
		if (mode == 4) UAM_ASSERT(fixture.app.acp_sessions.front()->processing);
	}
}

UAM_TEST(ManagedSubagentArchivedHostIsExactOrExplicitlyUnknown)
{
	ManagedControlFixture fixture;
	const auto run = fixture.Add("root", {}, "completed");
	const ChatSession transcript = fixture.app.chats.back();
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, transcript));
	fixture.app.chats.pop_back();
	UAM_ASSERT_EQ(fixture.List().runs.front().host, std::optional<std::string>{"actual-child-host"});
	ChatSession rebound = transcript;
	rebound.agent_run_id = "foreign-run";
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, rebound));
	UAM_ASSERT(!fixture.List().runs.front().host.has_value());
	UAM_ASSERT(fixture.Cancel(run, fixture.List().scope));
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("completed"));
}

UAM_TEST(ManagedSubagentCancellationRetainsSchedulerPersistenceBarrierAndRetryIntent)
{
	ManagedControlFixture fixture;
	const auto run = fixture.Add("root", {}, "running");
	const auto transcript = fixture.app.agent_runs.front().transcript_chat_id;
	const auto page = fixture.List();
	fixture.app.pending_chat_save_at_by_chat_id[transcript] = 1.0;
	UAM_ASSERT(!fixture.Cancel(run, page.scope));
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.contains(run));
	UAM_ASSERT_EQ(uam::AgentRunLedger::LoadAll(fixture.app.data_root).runs.front().status, std::string("running"));
	fixture.app.pending_chat_save_at_by_chat_id.clear();
	UAM_ASSERT(fixture.Cancel(run, page.scope));
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("cancelled"));
	UAM_ASSERT(!fixture.app.pending_agent_run_cancellation_ids.contains(run));
}

UAM_TEST(ManagedSubagentRetryGuardRejectsReboundOwnershipAfterPendingStop)
{
	ManagedControlFixture fixture;
	const auto run = fixture.Add("root", {}, "running");
	const auto transcript = fixture.app.agent_runs.front().transcript_chat_id;
	const auto page = fixture.List();
	fixture.app.pending_chat_save_at_by_chat_id[transcript] = 1.0;
	UAM_ASSERT(!fixture.Cancel(run, page.scope));
	fixture.app.pending_chat_save_at_by_chat_id.clear();
	fixture.app.chats.back().agent_run_id = "unrelated-owner";
	std::string error;
	UAM_ASSERT(!uam::ManagedSubagentControlService::ValidateCancellationOwnership(fixture.app, run, &error));
	UAM_ASSERT(!fixture.Cancel(run, page.scope));
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1000);
	UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.contains(run));
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT_EQ(fixture.app.chats.back().agent_run_id, std::string("unrelated-owner"));
}

UAM_TEST(ManagedSubagentListRejectsMissingCyclicAndStaleLedgerIdentity)
{
	for (int mode = 0; mode < 4; ++mode)
	{
		ManagedControlFixture fixture;
		const auto run = fixture.Add();
		if (mode == 0) fixture.app.agent_runs.front().parent_run_id = uam::AgentRunLedger::NewRunId();
		if (mode == 1) fixture.app.agent_runs.front().parent_run_id = run;
		if (mode == 2) fixture.app.agent_runs.front().model_id = "different-model";
		if (mode == 3) fixture.app.chats.front().created_at = "2026-10-16 11:00:00";
		uam::ManagedSubagentPage page;
		std::string error;
		UAM_ASSERT(!uam::ManagedSubagentControlService::List(fixture.app, "root", &page, &error));
		UAM_ASSERT(page.runs.empty());
		UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.empty());
	}
}

UAM_TEST(ManagedSubagentDeferredCancellationRetainsOriginalAdmissionAcrossAllRebindings)
{
	for (int mode = 0; mode < 7; ++mode)
	{
		ManagedControlFixture fixture;
		const auto parent = fixture.Add();
		const auto child = fixture.Add("root", parent);
		const auto scope = fixture.List().scope;
		const auto child_transcript = fixture.app.agent_runs[1].transcript_chat_id;
		const auto parent_transcript = fixture.app.agent_runs[0].transcript_chat_id;
		fixture.app.pending_chat_save_at_by_chat_id[parent_transcript] = 1.0;
		fixture.app.pending_chat_save_at_by_chat_id[child_transcript] = 1.0;
		UAM_ASSERT(!fixture.Cancel(parent, scope));
		UAM_ASSERT(fixture.app.managed_subagent_cancellation_receipts.contains(parent));
		UAM_ASSERT(fixture.app.managed_subagent_cancellation_receipts.contains(child));
		fixture.app.pending_chat_save_at_by_chat_id.clear();
		if (mode == 0) fixture.app.chats.front().metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		if (mode == 1) fixture.app.chats.back().metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		if (mode == 2) fixture.app.data_root = fixture.temp.root / "replacement-data-root";
		if (mode == 3)
		{
			fixture.app.chats.back().id = "replacement-transcript";
			fixture.app.agent_runs[1].transcript_chat_id = fixture.app.chats.back().id;
			UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, fixture.app.agent_runs[1]));
		}
		if (mode == 4)
		{
			fixture.app.agent_runs[1].agent_id = "different-agent";
			UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, fixture.app.agent_runs[1]));
		}
		if (mode == 5) fixture.Add("root", parent, "completed");
		if (mode == 6) fixture.app.managed_subagent_control_incarnation = std::make_shared<const std::uint8_t>(0);
		auto replacement = std::make_unique<uam::AcpSessionState>();
		replacement->chat_id = fixture.app.agent_runs[1].transcript_chat_id;
		replacement->provider_id = "codex-cli";
		replacement->managed_agent_run_id = child;
		replacement->processing = true;
		fixture.app.acp_sessions.push_back(std::move(replacement));
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1000);
		UAM_ASSERT_EQ(fixture.app.agent_runs[0].status, std::string("queued"));
		UAM_ASSERT_EQ(fixture.app.agent_runs[1].status, std::string("queued"));
		UAM_ASSERT(fixture.app.acp_sessions.front()->processing);
		UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.contains(parent));
		UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.contains(child));
		if (mode == 2) UAM_ASSERT(!fs::exists(fixture.app.data_root / "agent-runs"));
	}
}

UAM_TEST(ManagedSubagentInternalCancellationRetriesBypassGuiAdmissionAndUnrelatedInventory)
{
	for (int mode = 0; mode < 3; ++mode)
	{
		ManagedControlFixture fixture;
		const auto run = fixture.Add("root", {}, mode == 2 ? "running" : "queued");
		fixture.app.chats.back().execution_host_id = "local";
		if (mode == 0) fixture.app.chats.front().goal_owner_chat_id = "visible-owner";
		if (mode == 1) fixture.app.chats.front().temporary_parent_chat_id = "visible-owner";
		if (mode == 2)
		{
			fixture.app.chats.front().goal_owner_chat_id = "visible-owner";
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = fixture.app.agent_runs.front().transcript_chat_id;
			session->managed_agent_run_id = run;
			session->managed_cancellation_pending = true;
			fixture.app.acp_sessions.push_back(std::move(session));
		}
		const auto transcript = fixture.app.agent_runs.front().transcript_chat_id;
		fixture.app.pending_chat_save_at_by_chat_id[transcript] = 1.0;
		std::string error;
		UAM_ASSERT(!uam::AgentRunScheduler::CancelTree(fixture.app, run, &error));
		UAM_ASSERT(fixture.app.managed_subagent_cancellation_receipts.empty());
		// Synthetic, unrelated records must not trigger global GUI inventory/identity admission.
		fixture.app.agent_runs.emplace_back();
		fixture.app.agent_runs.back().status = "interrupted";
		fixture.app.pending_chat_save_at_by_chat_id.clear();
		UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, 1001));
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("cancelled"));
		UAM_ASSERT(!fixture.app.pending_agent_run_cancellation_ids.contains(run));
		UAM_ASSERT(fixture.app.managed_subagent_cancellation_receipts.empty());
	}
}

UAM_TEST(ManagedSubagentOpenCodeStartupCanonicalModelRetainsStopAndRejectsRealRebind)
{
	for (bool rebind : {false, true})
	{
		ManagedControlFixture fixture;
		const auto run = fixture.Add("root", {}, "running");
		auto& record = fixture.app.agent_runs.front();
		record.provider_id = "opencode-cli";
		record.model_id = "vendor/MODEL";
		auto& chat = fixture.app.chats.back();
		chat.provider_id = record.provider_id;
		chat.model_id = record.model_id;
		chat.execution_host_id = "local";
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, record));
		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = chat.id;
		session->provider_id = "opencode-cli";
		session->managed_agent_run_id = run;
		session->running = session->session_ready = true;
		session->session_id = "actual-owned-native-session";
		session->current_model_id = "vendor/model";
		uam::AcpModelState advertised;
		advertised.id = "vendor/model";
		session->available_models.push_back(advertised);
		// Execute the actual startup resolver path: it canonicalises chat.model_id before a write.
		UAM_ASSERT(!uam::acp_detail::SendStartupModelIfNeeded(*session, chat));
		UAM_ASSERT_EQ(chat.model_id, std::string("vendor/model"));
		session->running = false;
		fixture.app.acp_sessions.push_back(std::move(session));
		const auto page = fixture.List();
		UAM_ASSERT(page.runs.front().can_cancel);
		UAM_ASSERT(page.runs.front().host.has_value());
		fixture.app.pending_chat_save_at_by_chat_id[chat.id] = 1.0;
		UAM_ASSERT(!fixture.Cancel(run, page.scope));
		fixture.app.pending_chat_save_at_by_chat_id.clear();
		if (rebind) fixture.app.chats.back().model_id = "vendor/unrelated-model";
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1000);
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string(rebind ? "running" : "cancelled"));
		if (rebind) UAM_ASSERT_EQ(fixture.app.chats.back().model_id, std::string("vendor/unrelated-model"));
	}
}

UAM_TEST(ManagedSubagentDetachedMetadataReadNeverMergesOversizedPrivateSidecars)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "completed");
	const ChatSession transcript = fixture.app.chats.back();
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, transcript));
	fixture.app.chats.pop_back();
	const auto primary = AppPaths::UamChatFilePath(fixture.app.data_root, transcript.id);
	const std::string primary_before = ReadFile(primary);
	const std::string private_bytes(2U * 1024U * 1024U, 'X');
	UAM_ASSERT(uam::io::WriteTextFile(AppPaths::UamChatSummaryFilePath(fixture.app.data_root, transcript.id), private_bytes));
	// This is QueueJournalPath's real path; the reader must never open this prompt sidecar.
	fs::create_directories(fixture.app.data_root / "queue-outboxes");
	UAM_ASSERT(uam::io::WriteTextFile(fixture.app.data_root / "queue-outboxes" / (transcript.id + ".json"), private_bytes));
	uam::ManagedSubagentSnapshot snapshot;
	std::string error;
	UAM_ASSERT(uam::ManagedSubagentControlService::Capture(fixture.app, "root", &snapshot, &error));
	const auto read = uam::ManagedSubagentControlService::ReadDetached(snapshot);
	UAM_ASSERT(read.ready);
	UAM_ASSERT_EQ(read.page.runs.front().host, std::optional<std::string>{"actual-child-host"});
	UAM_ASSERT_EQ(read.archive_bytes_read, primary_before.size());
	UAM_ASSERT(read.archive_bytes_read < uam::ManagedSubagentControlService::MaxArchivedMetadataBytes);
	UAM_ASSERT_EQ(ReadFile(primary), primary_before);
}

UAM_TEST(ManagedSubagentDetachedReadRevalidatesOriginalOwnerBeforePublishOrCancel)
{
	for (int mode = 0; mode < 4; ++mode)
	{
		ManagedControlFixture fixture;
		const auto run = fixture.Add();
		const auto scope = fixture.List().scope;
		uam::ManagedSubagentSnapshot snapshot;
		UAM_ASSERT(uam::ManagedSubagentControlService::Capture(fixture.app, "root", &snapshot, nullptr, run));
		const auto read = uam::ManagedSubagentControlService::ReadDetached(snapshot, false);
		UAM_ASSERT(read.ready);
		if (mode == 0) fixture.app.chats.front().metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		if (mode == 1) fixture.app.chats.back().metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		if (mode == 2) fixture.app.data_root = fixture.temp.root / "new-data-root";
		if (mode == 3) fixture.app.agent_runs.front().agent_id = "different-agent";
		UAM_ASSERT(!uam::ManagedSubagentControlService::MatchesSnapshot(fixture.app, snapshot));
		UAM_ASSERT(!uam::ManagedSubagentControlService::CancelPrepared(fixture.app, "root", run, scope, snapshot, read));
		UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.empty());
		UAM_ASSERT(fixture.app.managed_subagent_cancellation_receipts.empty());
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("queued"));
	}
}

UAM_TEST(ManagedSubagentArchivedHostReadsShareOneAggregateMetadataBudget)
{
	ManagedControlFixture fixture;
	for (int i = 0; i < 24; ++i)
	{
		fixture.Add("root", {}, "completed");
		const auto& run = fixture.app.agent_runs.back();
		const auto path = AppPaths::UamChatFilePath(fixture.app.data_root, run.transcript_chat_id);
		fs::create_directories(path.parent_path());
		const auto primary = nlohmann::json{{"id", run.transcript_chat_id}, {"agent_run_id", run.id},
		    {"provider_id", run.provider_id}, {"model_id", run.model_id}, {"execution_host_id", "archive-host"},
		    {"messages", nlohmann::json::array({{{"content", std::string(60000, 'P')}}})}};
		UAM_ASSERT(uam::io::WriteTextFile(path, primary.dump()));
	}
	fixture.app.chats.resize(2);
	uam::ManagedSubagentSnapshot snapshot;
	UAM_ASSERT(uam::ManagedSubagentControlService::Capture(fixture.app, "root", &snapshot));
	const auto read = uam::ManagedSubagentControlService::ReadDetached(snapshot);
	if (!read.ready) throw TestFailure("Archived metadata read not ready: " + read.error);
	UAM_ASSERT(read.ready);
	UAM_ASSERT(read.archive_bytes_read <= uam::ManagedSubagentControlService::MaxArchiveTotalBytes);
	UAM_ASSERT(read.archive_bytes_read > 60000);
	UAM_ASSERT(std::ranges::any_of(read.page.runs, [](const auto& row) { return !row.host.has_value(); }));
	UAM_ASSERT(std::ranges::any_of(read.page.runs, [](const auto& row) { return row.host == std::optional<std::string>{"archive-host"}; }));
	UAM_ASSERT(uam::ManagedSubagentControlService::ToJson(read.page).dump().find(std::string(100, 'P')) == std::string::npos);
}

UAM_TEST(ManagedSubagentRestartRequiredEffortInheritanceIsScopedToEffectiveModel)
{
	for (const std::string provider : {"gemini-cli", "codex-cli"})
	{
		for (bool same_model : {false, true})
		{
			ManagedControlFixture fixture;
			const auto workspace = fixture.temp.root / "workspace";
			fs::create_directories(workspace);
			fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
			auto& root = fixture.app.chats.front();
			root.provider_id = provider;
			root.model_id = provider == "gemini-cli" ? "gemini-3-pro-preview" : "parent-model";
			root.reasoning_effort = "high";
			root.workspace_directory = workspace.string();
			const auto requested = same_model ? root.model_id : "different-model";
			const auto parent_model = root.model_id;
			std::string run_id, error;
			UAM_ASSERT(uam::AgentRunScheduler::Enqueue(fixture.app, "root", {}, "plan", "Inspect.", &run_id, &error, provider, requested));
			const auto& transcript = fixture.app.chats.back();
			UAM_ASSERT_EQ(transcript.model_id, requested);
			UAM_ASSERT_EQ(transcript.reasoning_effort, provider == "gemini-cli" && !same_model ? std::string{} : std::string("high"));
			const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, transcript.id);
			UAM_ASSERT(saved.has_value());
			UAM_ASSERT_EQ(saved->reasoning_effort, transcript.reasoning_effort);
			UAM_ASSERT_EQ(fixture.app.chats.front().model_id, parent_model);
			UAM_ASSERT_EQ(fixture.app.chats.front().reasoning_effort, std::string("high"));
		}
	}
}

UAM_TEST(ManagedSubagentInheritsTheSavedEffortOfItsParentsModel)
{
	const std::map<std::string, std::string> choices = {{"effort", "high"}, {"thinking", "on"}};
	const std::map<std::string, std::string> without_effort = {{"thinking", "on"}};
	const auto child_choices = [&](const std::string& model, const std::optional<std::string>& effort)
	{
		ManagedControlFixture fixture;
		const auto workspace = fixture.temp.root / "workspace";
		fs::create_directories(workspace);
		fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		auto& root = fixture.app.chats.front();
		root.provider_id = "opencode-cli";
		root.model_id = "vendor/parent-model";
		root.provider_option_choices = choices;
		root.workspace_directory = workspace.string();
		std::string run_id, error;
		if (!uam::AgentRunScheduler::Enqueue(fixture.app, "root", {}, "plan", "Inspect.", &run_id, &error, "opencode-cli", model, false, effort))
			throw TestFailure(error);
		const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.app.chats.back().id);
		UAM_ASSERT(saved.has_value());
		UAM_ASSERT(fixture.app.chats.front().provider_option_choices == choices);
		return saved->provider_option_choices;
	};
	UAM_ASSERT(child_choices("", std::nullopt) == choices);
	UAM_ASSERT(child_choices("vendor/parent-model", std::nullopt) == choices);
	UAM_ASSERT(child_choices("vendor/other-model", std::nullopt).empty());
	UAM_ASSERT(child_choices("", std::string{}) == without_effort);
}

UAM_TEST(ManagedSubagentFinishedEpochPersistsAndLegacyRecordsRemainUnknown)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "completed");
	auto& run = fixture.app.agent_runs.front();
	run.finished_at_epoch_ms = 1792141380123LL;
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	UAM_ASSERT_EQ(uam::AgentRunLedger::LoadAll(fixture.app.data_root).runs.front().finished_at_epoch_ms, run.finished_at_epoch_ms);
	UAM_ASSERT_EQ(uam::ManagedSubagentControlService::ToJson(fixture.List())["runs"][0]["finishedAtEpochMs"], nlohmann::json(run.finished_at_epoch_ms));
	const auto path = fixture.app.data_root / "agent-runs" / (run.id + ".json");
	auto json = nlohmann::json::parse(ReadFile(path));
	json.erase("finishedAtEpochMs");
	UAM_ASSERT(uam::io::WriteTextFile(path, json.dump()));
	UAM_ASSERT_EQ(uam::AgentRunLedger::LoadAll(fixture.app.data_root).runs.front().finished_at_epoch_ms, int64_t{0});
	run.finished_at_epoch_ms = -1;
	UAM_ASSERT(!uam::AgentRunLedger::Save(fixture.app.data_root, run));
	fs::remove(uam::io::MakeBackupPath(path));
	json["finishedAtEpochMs"] = -1;
	UAM_ASSERT(uam::io::WriteTextFile(path, json.dump()));
	const auto invalid = uam::AgentRunLedger::LoadAll(fixture.app.data_root);
	UAM_ASSERT(invalid.runs.empty());
	UAM_ASSERT(!invalid.errors.empty());
}

UAM_TEST(ManagedSubagentTerminalWritersCaptureEpochWithoutParsingLocalStrings)
{
	for (int mode = 0; mode < 4; ++mode)
	{
		ManagedControlFixture fixture;
		const auto run = fixture.Add("root", {}, mode == 0 ? "queued" : "running");
		fixture.app.chats.back().execution_host_id = "local";
		const auto before = uam::time::SystemEpochMillisecondsNow();
		if (mode < 2)
		{
			UAM_ASSERT(uam::AgentRunScheduler::CancelTree(fixture.app, run));
			UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("cancelled"));
		}
		if (mode == 2)
		{
			UAM_ASSERT(uam::AgentRunLedger::MarkNonterminalInterrupted(fixture.app.data_root, &fixture.app.agent_runs, "test_restart"));
			UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("interrupted"));
		}
		if (mode == 3)
		{
			fixture.app.agent_runs.front().expected_turn_serial = 1;
			UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, fixture.app.agent_runs.front()));
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = fixture.app.agent_runs.front().transcript_chat_id;
			session->managed_agent_run_id = run;
			session->provider_id = "codex-cli";
			session->last_settled_turn_serial = 1;
			session->last_turn_outcome = "completed";
			fixture.app.acp_sessions.push_back(std::move(session));
			UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, 1000));
			UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("completed"));
		}
		const auto after = uam::time::SystemEpochMillisecondsNow();
		const auto finished = fixture.app.agent_runs.front().finished_at_epoch_ms;
		UAM_ASSERT(finished >= before && finished <= after);
		UAM_ASSERT_EQ(uam::AgentRunLedger::LoadAll(fixture.app.data_root).runs.front().finished_at_epoch_ms, finished);
		const auto expected_local = uam::time::detail::FormatTimestamp(
		    uam::time::detail::LocalTimeSnapshot(static_cast<std::time_t>(finished / 1000)), uam::time::kLocalDisplayTimestampFormat);
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().finished_at, expected_local);
	}
}

UAM_TEST(ManagedSubagentResumeResetsFinishedEpochOnFreshQueuedRun)
{
	ManagedControlFixture fixture;
	const auto old = fixture.Add("root", {}, "interrupted");
	fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	fixture.app.agent_runs.front().finished_at_epoch_ms = 1792141380123LL;
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, fixture.app.agent_runs.front()));
	std::string resumed, error;
	UAM_ASSERT(uam::AgentRunScheduler::ResumeInterrupted(fixture.app, old, &resumed, &error));
	UAM_ASSERT_EQ(fixture.app.agent_runs.back().status, std::string("queued"));
	UAM_ASSERT(fixture.app.agent_runs.back().finished_at.empty());
	UAM_ASSERT_EQ(fixture.app.agent_runs.back().finished_at_epoch_ms, int64_t{0});
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().finished_at_epoch_ms, int64_t{1792141380123LL});
}

UAM_TEST(ManagedSubagentStaleGuiReceiptCannotWriteShutdownStateIntoReplacementRoot)
{
	ManagedControlFixture fixture;
	const auto run = fixture.Add();
	const auto scope = fixture.List().scope;
	fixture.app.pending_chat_save_at_by_chat_id[fixture.app.agent_runs.front().transcript_chat_id] = 1.0;
	UAM_ASSERT(!fixture.Cancel(run, scope));
	fixture.app.pending_chat_save_at_by_chat_id.clear();
	fixture.app.data_root = fixture.temp.root / "replacement-data";
	(void)uam::AgentRunScheduler::InterruptForShutdown(fixture.app);
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("queued"));
	UAM_ASSERT(!fs::exists(fixture.app.data_root / "agent-runs"));
}

UAM_TEST(ManagedSubagentInternalRemoteCancellationRetainsExistingSaveAndStopRetry)
{
	ManagedControlFixture fixture;
	const auto run = fixture.Add("root", {}, "running");
	fixture.app.chats.front().goal_owner_chat_id = "visible-owner";
	auto& transcript = fixture.app.chats.back();
	transcript.execution_host_id = "ssh-test";
	transcript.remote_turn_reconnect_pending = true;
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, transcript));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = transcript.id;
	session->managed_agent_run_id = run;
	session->managed_launch_attempted = true;
	session->running = session->processing = true;
	session->prompt_request_id = 7;
	std::string process_error;
#if defined(_WIN32)
	const std::vector<std::string> argv = {"cmd.exe", "/d", "/s", "/c", "set /p line= & exit /b 0"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "IFS= read -r line; exit 0"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(*session, fixture.temp.root, argv, &process_error));
	fixture.app.acp_sessions.push_back(std::move(session));
	const auto original_root = fixture.app.data_root;
	const auto blocked = fixture.temp.root / "blocked-data-root";
	UAM_ASSERT(uam::io::WriteTextFile(blocked, "blocked"));
	fixture.app.data_root = blocked;
	UAM_ASSERT(!uam::AgentRunScheduler::CancelTree(fixture.app, run));
	UAM_ASSERT(fixture.app.acp_sessions.front()->managed_cancellation_pending);
	UAM_ASSERT(fixture.app.managed_subagent_cancellation_receipts.empty());
	for (int attempt = 0; attempt < 100 && !fixture.app.pending_acp_remote_stops.empty(); ++attempt)
	{
		(void)uam::PollAllAcpSessions(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.contains(transcript.id));
	UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(fixture.app, 1000));
	fixture.app.data_root = original_root;
	uam::FlushPendingChatSaves(fixture.app, true);
	UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1001);
	for (int attempt = 0; attempt < 100 && !fixture.app.pending_acp_remote_stops.empty(); ++attempt)
	{
		(void)uam::PollAllAcpSessions(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, 1002));
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("cancelled"));
	UAM_ASSERT(fixture.app.managed_subagent_cancellation_receipts.empty());
	UAM_ASSERT(fixture.app.agent_runs.front().finished_at_epoch_ms > 0);
}

UAM_TEST(ManagedSubagentReadOnlyLedgerCannotRollBackConcurrentTerminalSave)
{
	for (bool unrelated_root : {false, true})
	{
		ManagedControlFixture fixture;
		const auto owned = fixture.Add("root", {}, "running");
		const auto foreign = fixture.Add("other-root", {}, "running");
		const auto target = unrelated_root ? foreign : owned;
		const auto path = fixture.app.data_root / "agent-runs" / (target + ".json");
		const auto initial = ReadFile(path);
		uam::ManagedSubagentSnapshot snapshot;
		UAM_ASSERT(uam::ManagedSubagentControlService::Capture(fixture.app, "root", &snapshot));
		std::promise<void> sampled;
		auto sample_ready = sampled.get_future();
		std::promise<void> release;
		auto released = release.get_future().share();
		auto reader = std::async(std::launch::async, [snapshot, path, &sampled, released]()
		{
			return uam::ManagedSubagentControlService::ReadDetached(snapshot, false, [&](const fs::path& primary)
			{
				if (primary != path) return;
				sampled.set_value();
				released.wait();
			});
		});
		struct ReleaseOnExit
		{
			std::promise<void>& promise;
			bool done = false;
			void Release() { if (!done) { promise.set_value(); done = true; } }
			~ReleaseOnExit() { Release(); }
		} unblock{release};
		UAM_ASSERT(sample_ready.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
		// Execute the real scheduler terminal writer while the actual listing read is held
		// between its size admission and primary read. The backup is now the old running run.
		const bool cancelled = uam::AgentRunScheduler::CancelTree(fixture.app, target);
		const auto newest = ReadFile(path);
		const auto backup = ReadFile(uam::io::MakeBackupPath(path));
		unblock.Release();
		const auto read = reader.get();
		UAM_ASSERT(cancelled);
		UAM_ASSERT(!read.ready);
		UAM_ASSERT(newest.size() != initial.size());
		UAM_ASSERT_EQ(backup, initial);
		UAM_ASSERT_EQ(ReadFile(path), newest);
		UAM_ASSERT_EQ(ReadFile(uam::io::MakeBackupPath(path)), backup);
		const auto durable = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
		UAM_ASSERT(durable.errors.empty());
		const auto saved = std::ranges::find(durable.runs, target, &AgentRun::id);
		UAM_ASSERT(saved != durable.runs.end());
		UAM_ASSERT_EQ(saved->status, std::string("cancelled"));
		UAM_ASSERT_EQ(saved->root_chat_id, std::string(unrelated_root ? "other-root" : "root"));
		UAM_ASSERT(saved->finished_at_epoch_ms > 0);
		const auto live = std::ranges::find(fixture.app.agent_runs, target, &AgentRun::id);
		UAM_ASSERT_EQ(saved->finished_at_epoch_ms, live->finished_at_epoch_ms);
	}
}

UAM_TEST(ManagedSubagentReadOnlyLedgerNeverRepairsCorruptPrimaryButStartupStillRecovers)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "running");
	const auto run = fixture.app.agent_runs.front();
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	const auto path = fixture.app.data_root / "agent-runs" / (run.id + ".json");
	const auto backup = ReadFile(uam::io::MakeBackupPath(path));
	UAM_ASSERT(uam::io::WriteTextFile(path, "broken primary"));
	const auto readonly = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
	UAM_ASSERT(readonly.runs.empty());
	UAM_ASSERT(!readonly.errors.empty());
	UAM_ASSERT_EQ(ReadFile(path), std::string("broken primary"));
	UAM_ASSERT_EQ(ReadFile(uam::io::MakeBackupPath(path)), backup);
	const auto recovered = uam::AgentRunLedger::LoadAll(fixture.app.data_root);
	UAM_ASSERT_EQ(recovered.runs.size(), std::size_t{1});
	UAM_ASSERT_EQ(ReadFile(path), backup);
}

UAM_TEST(ManagedSubagentFreshExplicitStopReplacesStaleReceiptAndRejectsPendingDelegation)
{
	for (bool legacy_tree_growth : {false, true})
	{
		ManagedControlFixture fixture;
		const auto workspace = fixture.temp.root / "workspace";
		const auto agents = workspace / ".uam" / "agents";
		fs::create_directories(agents);
		UAM_ASSERT(uam::io::WriteTextFile(agents / "child.md",
		    "---\nversion: 1\nname: child\ndescription: Child\nmode: subagent\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\nInspect.\n"));
		UAM_ASSERT(uam::io::WriteTextFile(agents / "worker.md",
		    "---\nversion: 1\nname: worker\ndescription: Parent\nmode: subagent\nworkspaceAccess: read\nskills: []\ndelegates: [child]\n---\nCoordinate.\n"));
		fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		fixture.app.chats.front().provider_id = "codex-cli";
		fixture.app.chats.front().workspace_directory = workspace.string();
		fixture.app.chats.front().created_at = "1970-01-01 00:00:00";
		const auto parent = fixture.Add("root", {}, "running");
		const auto catalog = uam::AgentDefinitionService::Load(fixture.app.data_root, workspace);
		const auto worker = std::ranges::find(catalog.definitions, std::string("worker"), &uam::AgentDefinition::id);
		UAM_ASSERT(worker != catalog.definitions.end());
		auto& saved_parent = fixture.app.agent_runs.front();
		saved_parent.definition_hash = worker->definition_hash;
		saved_parent.definition_snapshot = worker->markdown_snapshot;
		saved_parent.definition_instructions = worker->instructions;
		saved_parent.delegates_snapshot = worker->delegates;
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, saved_parent));
		// Establish that the real Enqueue route admits this saved delegate before Stop.
		std::string child, error;
		UAM_ASSERT(uam::AgentRunScheduler::Enqueue(fixture.app, "root", parent, "child", "Inspect.", &child, &error, "codex-cli"));
		const auto original_scope = fixture.List().scope;
		for (const auto& run : fixture.app.agent_runs)
			fixture.app.pending_chat_save_at_by_chat_id[run.transcript_chat_id] = 1.0;
		UAM_ASSERT(!fixture.Cancel(parent, original_scope));
		const auto count = fixture.app.agent_runs.size();
		std::string denied;
		UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(fixture.app, "root", parent, "child", "Must not launch.", &denied, &error, "codex-cli"));
		UAM_ASSERT(denied.empty());
		UAM_ASSERT_EQ(fixture.app.agent_runs.size(), count);
		UAM_ASSERT(error.find("stopping") != std::string::npos);
		fixture.app.pending_chat_save_at_by_chat_id.clear();
		if (legacy_tree_growth)
			fixture.Add("root", parent, "completed"); // already-existing stale tree from an older admission
		else
			fixture.app.chats.back().metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		UAM_ASSERT(!uam::ManagedSubagentControlService::ValidateCancellationOwnership(fixture.app, parent));
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1000);
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("running"));
		UAM_ASSERT(!fixture.Cancel(parent, original_scope)); // old explicit scope remains stale too
		const auto fresh = fixture.List();
		const auto row = std::ranges::find(fresh.runs, parent, &uam::ManagedSubagentRun::run_id);
		UAM_ASSERT(row != fresh.runs.end() && row->can_cancel);
		UAM_ASSERT(fixture.Cancel(parent, fresh.scope));
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("cancelled"));
		UAM_ASSERT_EQ(fixture.app.agent_runs[1].status, std::string("cancelled"));
		UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.empty());
		UAM_ASSERT(fixture.app.managed_subagent_cancellation_receipts.empty());
		UAM_ASSERT(fixture.app.queued_agent_run_ids.empty());
		UAM_ASSERT(fixture.app.acp_sessions.empty());
		const auto durable = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
		const auto saved = std::ranges::find(durable.runs, parent, &AgentRun::id);
		UAM_ASSERT(saved != durable.runs.end());
		UAM_ASSERT_EQ(saved->status, std::string("cancelled"));
		UAM_ASSERT(saved->finished_at_epoch_ms > 0);
	}
}

UAM_TEST(ManagedSubagentRevisionSignalsOnlyCommittedOwnedRunChanges)
{
	ManagedControlFixture fixture;
	const auto workspace = fixture.temp.root / "workspace";
	const auto agents = workspace / ".uam" / "agents";
	fs::create_directories(agents);
	UAM_ASSERT(uam::io::WriteTextFile(agents / "worker.md",
	    "---\nversion: 1\nname: worker\ndescription: Worker\nmode: subagent\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\nInspect.\n"));
	fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	for (auto& chat : fixture.app.chats.EditAll())
	{
		chat.created_at = "1970-01-01 00:00:00";
		chat.provider_id = "codex-cli";
		chat.workspace_directory = workspace.string();
	}
	fixture.app.chats.shrink_to_fit(); // Enqueue must reacquire the root after possible vector growth.
	const auto revision = [&](const std::string& id)
	{
		return ChatDomainService().FindChatById(fixture.app, id)->managed_subagent_revision;
	};
	std::string run, foreign, error;
	UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(fixture.app, "root", {}, "missing", "Inspect.", &run, &error));
	UAM_ASSERT_EQ(revision("root"), std::uint64_t{0});
	UAM_ASSERT(uam::AgentRunScheduler::Enqueue(fixture.app, "root", {}, "worker", "Inspect.", &run, &error));
	UAM_ASSERT_EQ(revision("root"), std::uint64_t{1});
	UAM_ASSERT_EQ(revision("other-root"), std::uint64_t{0});
	UAM_ASSERT(uam::AgentRunScheduler::Enqueue(fixture.app, "other-root", {}, "worker", "Inspect.", &foreign, &error));
	UAM_ASSERT_EQ(revision("root"), std::uint64_t{1});
	UAM_ASSERT_EQ(revision("other-root"), std::uint64_t{1});
	UAM_ASSERT(fixture.Cancel(run, fixture.List().scope));
	UAM_ASSERT_EQ(revision("root"), std::uint64_t{2});
	UAM_ASSERT_EQ(revision("other-root"), std::uint64_t{1});
	UAM_ASSERT(uam::AgentRunScheduler::CancelTree(fixture.app, run));
	UAM_ASSERT_EQ(revision("root"), std::uint64_t{2});
	const auto data_root = fixture.app.data_root;
	const auto blocked = fixture.temp.root / "blocked-root";
	UAM_ASSERT(uam::io::WriteTextFile(blocked, "blocked"));
	fixture.app.data_root = blocked;
	UAM_ASSERT(!uam::AgentRunScheduler::CancelTree(fixture.app, foreign));
	UAM_ASSERT_EQ(revision("other-root"), std::uint64_t{1});
	fixture.app.data_root = data_root;
	UAM_ASSERT(uam::AgentRunScheduler::CancelTree(fixture.app, foreign));
	UAM_ASSERT_EQ(revision("other-root"), std::uint64_t{2});
	UAM_ASSERT_EQ(revision("root"), std::uint64_t{2});
	const auto root = *ChatDomainService().FindChatById(fixture.app, "root");
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, root));
	const auto reloaded = ChatRepository::LoadLocalChat(fixture.app.data_root, "root");
	UAM_ASSERT(reloaded.has_value());
	UAM_ASSERT_EQ(reloaded->managed_subagent_revision, std::uint64_t{0});
}

UAM_TEST(ManagedSubagentRevisionIsFrontendScalarAndFingerprintInput)
{
	ManagedControlFixture fixture;
	fixture.app.chats.front().managed_subagent_revision = 7;
	const auto before = uam::StateSerializer::SerializeFingerprint(fixture.app);
	const auto root = uam::StateSerializer::SerializeSession(fixture.app.chats.front());
	const auto foreign = uam::StateSerializer::SerializeSession(fixture.app.chats[1]);
	UAM_ASSERT_EQ(root.at("managedSubagentRevision"), nlohmann::json(7));
	UAM_ASSERT_EQ(foreign.at("managedSubagentRevision"), nlohmann::json(0));
	fixture.app.chats.front().managed_subagent_revision = 8;
	UAM_ASSERT(before != uam::StateSerializer::SerializeFingerprint(fixture.app));
}

UAM_TEST(ManagedSubagentLazyRootHydrationPreservesEphemeralRevisionAndIncarnation)
{
	ManagedControlFixture fixture;
	auto& root = fixture.app.chats.front();
	root.managed_subagent_revision = 7;
	ChatDomainService().AddMessage(root, MessageRole::User, "Durable lazy-root history.");
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, root));
	const auto lazy = ChatRepository::LoadLocalChat(fixture.app.data_root, "root", false);
	UAM_ASSERT(lazy.has_value());
	UAM_ASSERT(!lazy->messages_loaded && lazy->messages.empty());
	UAM_ASSERT_EQ(lazy->managed_subagent_revision, std::uint64_t{0});
	root = *lazy;
	root.managed_subagent_revision = 7; // current manager's lifecycle signal on this lazy incarnation
	const auto incarnation = root.metadata_incarnation;
	fixture.app.chats[1].managed_subagent_revision = 3;
	std::string error;
	UAM_ASSERT(ChatRepository::HydrateChatMessages(fixture.app.data_root, root, &error));
	UAM_ASSERT(root.messages_loaded);
	UAM_ASSERT_EQ(root.messages.size(), std::size_t{1});
	UAM_ASSERT_EQ(root.messages.front().content, std::string("Durable lazy-root history."));
	UAM_ASSERT_EQ(root.metadata_incarnation, incarnation);
	UAM_ASSERT_EQ(root.managed_subagent_revision, std::uint64_t{7});
	UAM_ASSERT_EQ(fixture.app.chats[1].managed_subagent_revision, std::uint64_t{3});
	UAM_ASSERT_EQ(uam::StateSerializer::SerializeSession(root).at("managedSubagentRevision"), nlohmann::json(7));
	const auto reloaded = ChatRepository::LoadLocalChat(fixture.app.data_root, "root");
	UAM_ASSERT(reloaded.has_value());
	UAM_ASSERT_EQ(reloaded->managed_subagent_revision, std::uint64_t{0});
	UAM_ASSERT(reloaded->metadata_incarnation != incarnation);
}

UAM_TEST(StateSerializerCountsManagedChildrenWithoutExposingHiddenChats)
{
	ManagedControlFixture fixture;
	const auto parent = fixture.Add("root", {}, "completed");
	fixture.Add("root", parent, "completed");
	fixture.Add("other-root", {}, "completed");
	for (const bool summary : {false, true})
	{
		const auto state = uam::StateSerializer::Serialize(fixture.app, summary);
		UAM_ASSERT_EQ(state.at("chats").size(), std::size_t{2});
		for (const auto& row : state.at("chats"))
		{
			const auto id = row.at("id").get<std::string>();
			UAM_ASSERT_EQ(row.at("managedSubagentCount"), nlohmann::json(id == "root" ? 2 : 1));
		}
		UAM_ASSERT(state.dump().find("PRIVATE-PROMPT") == std::string::npos);
		UAM_ASSERT(state.dump().find("PRIVATE-DEFINITION") == std::string::npos);
	}
	const auto before = uam::StateSerializer::SerializeFingerprint(fixture.app);
	UAM_ASSERT_EQ(before.at("chats").size(), std::size_t{2});
	for (const auto& row : before.at("chats"))
		UAM_ASSERT_EQ(row.at("managedSubagentCount"), nlohmann::json(row.at("id") == "root" ? 2 : 1));
	fixture.app.agent_runs.pop_back();
	const auto after = uam::StateSerializer::SerializeFingerprint(fixture.app);
	UAM_ASSERT(before != after);
	for (const auto& row : after.at("chats"))
		UAM_ASSERT_EQ(row.at("managedSubagentCount"), nlohmann::json(row.at("id") == "root" ? 2 : 0));
}

UAM_TEST(ManagedSubagentCardSummaryIsOwnedOutputWithoutPromptOrDiagnostic)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "completed");
	fixture.Add("other-root", {}, "completed");
	auto& visible = fixture.app.agent_runs.front();
	visible.result_excerpt = "Reviewed the changes.\nNo blocking findings.";
	visible.diagnostic = "PRIVATE-DIAGNOSTIC";
	fixture.app.agent_runs.back().result_excerpt = "PRIVATE-FOREIGN-RESULT";
	for (const auto& run : fixture.app.agent_runs) UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	const auto json = uam::ManagedSubagentControlService::ToJson(fixture.List());
	UAM_ASSERT_EQ(json.at("runs").size(), std::size_t(1));
	const auto& row = json.at("runs").front();
	UAM_ASSERT(row.contains("summary"));
	UAM_ASSERT_EQ(row.at("summary"), nlohmann::json("Reviewed the changes. No blocking findings."));
	UAM_ASSERT(json.dump().find("PRIVATE-") == std::string::npos);
}

UAM_TEST(ManagedSubagentCardSummaryCapsUtf8AtWholeCharacters)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "completed");
	auto& run = fixture.app.agent_runs.front();
	run.result_excerpt = std::string(1023, 'a') + "\xC3\xA9" + " trailing output";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	const auto json = uam::ManagedSubagentControlService::ToJson(fixture.List());
	UAM_ASSERT(json.at("runs").front().contains("summary"));
	UAM_ASSERT_EQ(json.at("runs").front().at("summary"), nlohmann::json(std::string(1023, 'a')));
	UAM_ASSERT_EQ(nlohmann::json::parse(json.dump()), json);
}

UAM_TEST(ManagedSubagentCardSummaryRejectsChangedDetachedOutput)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "completed");
	auto& run = fixture.app.agent_runs.front();
	run.result_excerpt = "First completed result";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	uam::ManagedSubagentSnapshot snapshot;
	std::string error;
	UAM_ASSERT(uam::ManagedSubagentControlService::Capture(fixture.app, "root", &snapshot, &error));
	run.result_excerpt = "Different completed result, unchanged timestamps";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	UAM_ASSERT(!uam::ManagedSubagentControlService::ReadDetached(snapshot).ready);
	UAM_ASSERT(!uam::ManagedSubagentControlService::MatchesSnapshot(fixture.app, snapshot));
}

UAM_TEST(ManagedSubagentCardSummaryDoesNotUseTheTaskAsFallback)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "running");
	const auto json = uam::ManagedSubagentControlService::ToJson(fixture.List());
	UAM_ASSERT(json.at("runs").front().contains("summary"));
	UAM_ASSERT_EQ(json.at("runs").front().at("summary"), nlohmann::json(""));
	UAM_ASSERT(json.dump().find("PRIVATE-") == std::string::npos);
}

UAM_TEST(ManagedSubagentResultCardCarriesItsOwnRecordedTiming)
{
	ManagedControlFixture fixture;
	{
		// Use the real domain constructor before any child captures this parent.
		const std::string root_id = fixture.app.chats.front().id;
		ChatSession root_parent = ChatDomainService().CreateNewChat({}, "codex-cli", false);
		root_parent.id = root_id;
		root_parent.branch_root_chat_id = root_id;
		fixture.app.chats.front() = std::move(root_parent);
	}
	const auto run_id = fixture.Add("root", {}, "running");
	auto& run = fixture.app.agent_runs.front();
	run.expected_turn_serial = 1;
	run.deliver_result_to_root_chat = true;
	run.started_at_epoch_ms = uam::time::SystemEpochMillisecondsNow() - 5000;
	run.deadline_at_epoch_ms = run.started_at_epoch_ms + 1800000;
	fixture.app.chats.back().execution_host_id = "local";
	fixture.app.chats.back().messages.push_back(Message{MessageRole::Assistant, "Recorded child result"});
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = run.transcript_chat_id;
	session->managed_agent_run_id = run_id;
	session->provider_id = run.provider_id;
	session->last_settled_turn_serial = 1;
	session->last_turn_outcome = "completed";
	fixture.app.acp_sessions.push_back(std::move(session));
	{
		// Result publication requires the same persisted parent that the real domain creates.
		auto& root_parent = fixture.app.chats.front();
		root_parent.branch_root_chat_id = root_parent.id;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, root_parent));
		const auto root_revision = ChatRepository::ChatStorageRevision(fixture.app.data_root, root_parent.id);
		UAM_ASSERT(root_revision.has_value());
		const auto reloaded_parent = ChatRepository::LoadLocalChat(fixture.app.data_root, root_parent.id, true, nullptr, false);
		UAM_ASSERT(reloaded_parent && reloaded_parent->messages_loaded);
		UAM_ASSERT_EQ(reloaded_parent->messages, root_parent.messages);
		UAM_ASSERT_EQ(reloaded_parent->branch_root_chat_id, root_parent.branch_root_chat_id);
		// Match the consumer's three load-cache projections without changing authored metadata.
		ChatSession persisted_parent = *reloaded_parent;
		persisted_parent.persisted_message_count = root_parent.persisted_message_count;
		persisted_parent.persisted_messages_digest = root_parent.persisted_messages_digest;
		persisted_parent.acp_queue_full_save_revision = root_parent.acp_queue_full_save_revision;
		UAM_ASSERT_EQ(ChatRepository::ChatMetadataFingerprint(fixture.app.data_root, persisted_parent),
		    ChatRepository::ChatMetadataFingerprint(fixture.app.data_root, root_parent));
		UAM_ASSERT_EQ(ChatRepository::ChatStorageRevision(fixture.app.data_root, root_parent.id), root_revision);
	}
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, 1000));
	UAM_ASSERT_EQ(run.status, std::string("completed"));
	UAM_ASSERT(run.root_result_delivered);
	const auto& root = fixture.app.chats.front();
	UAM_ASSERT(!root.messages.empty() && !root.messages.back().tool_calls.empty());
	const auto& tool = root.messages.back().tool_calls.front();
	UAM_ASSERT_EQ(tool.name, std::string("uam_agent_result"));
	const auto result = nlohmann::json::parse(tool.result_text);
	UAM_ASSERT(result.contains("startedAtEpochMs") && result.contains("finishedAtEpochMs"));
	UAM_ASSERT_EQ(result.at("runId"), nlohmann::json(run_id));
	UAM_ASSERT_EQ(result.at("providerId"), nlohmann::json("codex-cli"));
	UAM_ASSERT_EQ(result.at("result"), nlohmann::json("Recorded child result"));
	UAM_ASSERT_EQ(result.at("startedAtEpochMs"), nlohmann::json(run.started_at_epoch_ms));
	UAM_ASSERT_EQ(result.at("finishedAtEpochMs"), nlohmann::json(run.finished_at_epoch_ms));
	UAM_ASSERT_EQ(result.at("startedAt"), nlohmann::json(run.started_at));
	UAM_ASSERT_EQ(result.at("completedAt"), nlohmann::json(run.finished_at));
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, root.id);
	UAM_ASSERT(saved && !saved->messages.empty() && !saved->messages.back().tool_calls.empty());
	UAM_ASSERT_EQ(nlohmann::json::parse(saved->messages.back().tool_calls.front().result_text), result);
}


namespace
{
	ToolCall RecordedManagedCardTool()
	{
		ToolCall tool;
		tool.id = "recorded-managed-card";
		tool.name = "uam_agent_result";
		tool.is_sub_agent = true;
		tool.sub_agent_id = "managed-card-run";
		tool.args_json = R"({"runId":"managed-card-run","task":"PRIVATE_TASK"})";
		tool.result_text = nlohmann::json{
			{"runId", tool.sub_agent_id}, {"providerId", "codex-cli"},
			{"agentId", "reviewer"}, {"status", "completed"},
			{"result", "Recorded output"}, {"diagnostic", "PRIVATE_DIAGNOSTIC"},
			{"transcriptChatId", "PRIVATE_TRANSCRIPT"},
			{"startedAtEpochMs", 1792173600000LL}, {"finishedAtEpochMs", 1792173690000LL},
			{"startedAt", "2026-10-16T18:00:00Z"}, {"completedAt", "2026-10-16T18:01:30Z"}}.dump();
		tool.status = "completed";
		return tool;
	}
}

UAM_TEST(ManagedCardMetadataSurvivesDeferredSavedToolContent)
{
	ChatSession chat;
	chat.id = "card-parent";
	Message message{MessageRole::Assistant, "Done"};
	message.tool_calls.push_back(RecordedManagedCardTool());
	chat.messages.push_back(message);
	const auto page = uam::StateSerializer::SerializeMessagePage(chat, 10, std::nullopt, true);
	const auto& tool = page.at("messages").at(0).at("toolCalls").at(0);
	UAM_ASSERT(tool.value("contentDeferred", false));
	UAM_ASSERT(!tool.contains("content"));
	UAM_ASSERT(tool.contains("subAgentResultContent"));
	const auto card = nlohmann::json::parse(tool.at("subAgentResultContent").get<std::string>());
	UAM_ASSERT_EQ(card.at("result"), nlohmann::json("Recorded output"));
	UAM_ASSERT_EQ(card.at("runId"), nlohmann::json("managed-card-run"));
	UAM_ASSERT_EQ(card.at("finishedAtEpochMs"), nlohmann::json(1792173690000LL));
	UAM_ASSERT(card.dump().find("PRIVATE_") == std::string::npos);
	const auto ordinary = uam::StateSerializer::SerializeSession(chat);
	UAM_ASSERT_EQ(ordinary.at("messages").at(0).at("toolCalls").at(0).at("subAgentResultContent"), tool.at("subAgentResultContent"));
	UAM_ASSERT(ordinary.at("messages").at(0).at("toolCalls").at(0).value("content", "").starts_with("Arguments:"));
}

UAM_TEST(ManagedCardMetadataCapsOutputAndRejectsUnrelatedResults)
{
	ChatSession chat;
	Message message{MessageRole::Assistant, "Done"};
	ToolCall tool = RecordedManagedCardTool();
	auto result = nlohmann::json::parse(tool.result_text);
	result["result"] = std::string(1023, 'x') + "\xF0\x9F\x98\x80";
	tool.result_text = result.dump();
	message.tool_calls.push_back(tool);
	ToolCall unrelated = tool;
	unrelated.sub_agent_id = "other-run";
	message.tool_calls.push_back(unrelated);
	unrelated = tool; unrelated.is_sub_agent = false;
	message.tool_calls.push_back(unrelated);
	unrelated = tool; unrelated.name = "ordinary-tool";
	message.tool_calls.push_back(unrelated);
	unrelated = tool; unrelated.result_text = "{";
	message.tool_calls.push_back(unrelated);
	unrelated = tool; unrelated.result_text.assign(65537, 'x');
	message.tool_calls.push_back(unrelated);
	chat.messages.push_back(message);
	const auto serialized = uam::StateSerializer::SerializeSession(chat);
	const auto& tools = serialized.at("messages").at(0).at("toolCalls");
	UAM_ASSERT(tools.at(0).contains("subAgentResultContent"));
	const auto card = nlohmann::json::parse(tools.at(0).at("subAgentResultContent").get<std::string>());
	UAM_ASSERT_EQ(card.at("result").get<std::string>(), std::string(1023, 'x'));
	UAM_ASSERT(tools.at(0).at("subAgentResultContent").get<std::string>().size() <= 8192);
	for (std::size_t i = 1; i < tools.size(); ++i) UAM_ASSERT(!tools.at(i).contains("subAgentResultContent"));
}

UAM_TEST(ManagedCardMetadataProjectsLiveResultWithoutPrivateFields)
{
	uam::AppState app;
	ChatSession chat; chat.id = "live-card-parent";
	app.chats.push_back(chat); app.selected_chat_index = 0;
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	const auto saved = RecordedManagedCardTool();
	uam::AcpToolCallState tool;
	tool.id = saved.id; tool.title = saved.name; tool.status = saved.status;
	tool.is_sub_agent = true; tool.sub_agent_id = saved.sub_agent_id;
	tool.content = saved.result_text;
	session->tool_calls.push_back(tool); app.acp_sessions.push_back(std::move(session));
	const auto state = uam::StateSerializer::Serialize(app);
	const auto& projected = state.at("chats").at(0).at("acpSession").at("toolCalls").at(0);
	UAM_ASSERT(projected.contains("subAgentResultContent"));
	const auto card = nlohmann::json::parse(projected.at("subAgentResultContent").get<std::string>());
	UAM_ASSERT_EQ(card.at("providerId"), nlohmann::json("codex-cli"));
	UAM_ASSERT(card.dump().find("PRIVATE_") == std::string::npos);
}

UAM_TEST(ManagedSubagentListEmitsFirstTaskLineAsTitleWithoutTheRestOfThePromptOrResult)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "completed");
	fixture.Add("other-root", {}, "completed");
	auto& visible = fixture.app.agent_runs.front();
	visible.result_excerpt = "Reviewed. PRIVATE-RESULT stays only in the summary.";
	visible.diagnostic = "PRIVATE-DIAGNOSTIC";
	for (const auto& run : fixture.app.agent_runs) UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	const auto json = uam::ManagedSubagentControlService::ToJson(fixture.List());
	UAM_ASSERT_EQ(json.at("runs").size(), std::size_t(1));
	const auto& row = json.at("runs").front();
	UAM_ASSERT_EQ(row.at("taskTitle"), nlohmann::json("Review the sidebar diff."));
	UAM_ASSERT_EQ(row.at("agentId"), nlohmann::json("worker"));
	UAM_ASSERT_EQ(row.at("summary"), nlohmann::json("Reviewed. PRIVATE-RESULT stays only in the summary."));
	UAM_ASSERT(row.at("taskTitle").get<std::string>().find("PRIVATE-") == std::string::npos);
	UAM_ASSERT(row.at("summary").get<std::string>().find("Review the sidebar diff") == std::string::npos);
	UAM_ASSERT(json.dump().find("PRIVATE-PROMPT") == std::string::npos);
	UAM_ASSERT(json.dump().find("PRIVATE-DIAGNOSTIC") == std::string::npos);
	UAM_ASSERT_EQ(nlohmann::json::parse(json.dump()), json);
}

UAM_TEST(ManagedSubagentTaskTitleKeepsBlankFallbackAndOrdinaryPasswordPurpose)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "running");
	auto& run = fixture.app.agent_runs.front();
	for (const auto& [task, expected] : std::vector<std::pair<std::string, std::string>>{{"   \n\t \n", ""}, {"Implement password reset\nPRIVATE-PROMPT", "Implement password reset"}})
	{
		run.task = task;
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
		const auto json = uam::ManagedSubagentControlService::ToJson(fixture.List());
		UAM_ASSERT_EQ(json.at("runs").front().at("taskTitle"), nlohmann::json(expected));
		UAM_ASSERT(json.dump().find("PRIVATE-PROMPT") == std::string::npos);
	}
}

UAM_TEST(ManagedSubagentTaskTitleStopsAtFirstLineAndSentenceAndNormalizesControls)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "running");
	auto& run = fixture.app.agent_runs.front();
	const auto title = [&](const std::string& task)
	{
		run.task = task;
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
		return uam::ManagedSubagentControlService::ToJson(fixture.List()).at("runs").front().at("taskTitle");
	};
	UAM_ASSERT_EQ(title("\r\n  Audit the parser\tcarefully\nSecond line"), nlohmann::json("Audit the parser carefully"));
	UAM_ASSERT_EQ(title("Audit the whole parser module now. Then fix every bug."), nlohmann::json("Audit the whole parser module now."));
	UAM_ASSERT_EQ(title("Fix e.g. the parser"), nlohmann::json("Fix e.g. the parser"));
}

UAM_TEST(ManagedSubagentTaskTitleCapsAtCodePointsAndBytesOnWholeCharacters)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "running");
	auto& run = fixture.app.agent_runs.front();
	const auto title = [&](const std::string& task)
	{
		run.task = task;
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
		return uam::ManagedSubagentControlService::ToJson(fixture.List()).at("runs").front().at("taskTitle").get<std::string>();
	};
	UAM_ASSERT_EQ(title(std::string(500, 'a')), std::string(100, 'a'));
	// 100 four-byte characters would be 400 bytes: the 256-byte cap keeps 64 whole characters.
	std::string emoji;
	for (int i = 0; i < 100; ++i) emoji += "\xF0\x9F\x98\x80";
	UAM_ASSERT_EQ(title(emoji).size(), std::size_t(256));
	std::string two_byte;
	for (int i = 0; i < 200; ++i) two_byte += "\xC3\xA9";
	UAM_ASSERT_EQ(title(two_byte).size(), std::size_t(200));
}

UAM_TEST(ManagedSubagentTaskTitleKeepsOnlyStrictlyValidUtf8SoTheDtoIsAlwaysValidJson)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "running");
	auto& run = fixture.app.agent_runs.front();
	const std::vector<std::pair<std::string, std::string>> cases{
	    {"ok \x80 tail", "ok"}, {"ok \xC0\xAF tail", "ok"}, {"ok \xE0\x80\x80 tail", "ok"},
	    {"ok \xED\xA0\x80 tail", "ok"}, {"ok \xF4\x90\x80\x80 tail", "ok"},
	    {"ok \xF8\x88\x80\x80\x80 tail", "ok"}, {"ok \xE2\x82", "ok"}};
	for (const auto& [task, expected] : cases)
	{
		run.task = task; // Corrupt UTF-8 must not be written through the strict ledger serializer.
		uam::ManagedSubagentSnapshot snapshot;
		UAM_ASSERT(uam::ManagedSubagentControlService::Capture(fixture.app, "root", &snapshot));
		const auto detached = uam::ManagedSubagentControlService::ReadDetached(snapshot);
		UAM_ASSERT(!detached.ready); // Saved task differs: formatting-only, never an accepted owned read.
		UAM_ASSERT_EQ(detached.page.runs.size(), std::size_t{1});
		UAM_ASSERT_EQ(detached.page.runs.front().task_title, expected);
		const auto json = uam::ManagedSubagentControlService::ToJson(detached.page);
		const auto text = json.dump();
		UAM_ASSERT_EQ(nlohmann::json::parse(text), json);
		UAM_ASSERT_EQ(json.at("runs").front().at("taskTitle").get<std::string>(), expected);
	}
	run.task = "caf\xC3\xA9 \xF0\x9F\x98\x80";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	const auto valid = uam::ManagedSubagentControlService::ToJson(fixture.List());
	UAM_ASSERT_EQ(valid.at("runs").front().at("taskTitle").get<std::string>(), run.task);
	UAM_ASSERT_EQ(nlohmann::json::parse(valid.dump()), valid);
}

UAM_TEST(ManagedSubagentDetachedReadRequiresTheSavedTaskToProduceTheSameTitle)
{
	ManagedControlFixture fixture;
	fixture.Add("root", {}, "running");
	auto& run = fixture.app.agent_runs.front();
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	uam::ManagedSubagentSnapshot snapshot;
	std::string error;
	UAM_ASSERT(uam::ManagedSubagentControlService::Capture(fixture.app, "root", &snapshot, &error));
	const auto ready = uam::ManagedSubagentControlService::ReadDetached(snapshot);
	UAM_ASSERT(ready.ready);
	UAM_ASSERT_EQ(ready.page.runs.front().task_title, std::string("Review the sidebar diff."));
	run.task = "A different task rewritten on disk only";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	UAM_ASSERT(!uam::ManagedSubagentControlService::ReadDetached(snapshot).ready);
}

// DATA-only ordering control. Disconnected metadata is not live process ownership evidence.
UAM_TEST(ManagedSubagentDeadlineRefusalKeepsDisconnectedRunNonterminal)
{
	ManagedControlFixture fixture;
	fixture.app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
	const std::string run_id = fixture.Add("root", {}, "running");
	AgentRun& run = fixture.app.agent_runs.front();
	run.expected_turn_serial = 1;
	run.deliver_result_to_root_chat = true;
	UAM_ASSERT(!run.managed_continuation && run.finished_at.empty() && !run.root_result_delivered);
	const int64_t deadline = run.deadline_at_epoch_ms;
	UAM_ASSERT(deadline > run.started_at_epoch_ms);
	fixture.app.agent_run_deadline_steady_ms[run_id] = deadline;
	ChatSession& root = fixture.app.chats.front();
	ChatSession& transcript = fixture.app.chats.back();
	root.messages_loaded = true;
	transcript.messages_loaded = true;
	ChatDomainService().AddMessage(root, MessageRole::User, "Keep the managed result pending until retirement is confirmed.");
	ChatDomainService().AddMessage(transcript, MessageRole::Assistant, "Private retained DATA excerpt.");
	transcript.remote_turn_reconnect_pending = true;
	UAM_ASSERT(transcript.execution_host_id != uam::execution_hosts::kLocalHostId);
	UAM_ASSERT(root.goals.empty() && transcript.goals.empty());
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, root));
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, transcript));
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	const auto saved_before = uam::AgentRunLedger::LoadAll(fixture.app.data_root).runs;
	UAM_ASSERT_EQ(saved_before.size(), std::size_t{1});
	UAM_ASSERT_EQ(saved_before.front().status, std::string("running"));
	const auto root_before = ChatRepository::LoadLocalChat(fixture.app.data_root, root.id, true, nullptr, false);
	const auto transcript_before = ChatRepository::LoadLocalChat(fixture.app.data_root, transcript.id, true, nullptr, false);
	UAM_ASSERT(root_before && transcript_before);
	UAM_ASSERT_EQ(root_before->messages, root.messages);
	UAM_ASSERT_EQ(transcript_before->messages, transcript.messages);
	UAM_ASSERT(transcript_before->remote_turn_reconnect_pending);
	const auto root_messages = root.messages;
	const std::string root_id = root.id;
	const std::string transcript_id = transcript.id;
	const std::size_t chat_count = fixture.app.chats.size();

	auto inert = std::make_unique<uam::AcpSessionState>();
	inert->chat_id = transcript_id;
	inert->provider_id = run.provider_id;
	inert->managed_agent_run_id = run_id;
	inert->processing = true;
	inert->reconnect_pending = true;
	inert->recovering_remote_turn = true;
	// No managed_launch_attempted, process identity, transport, Stop task or native RPC is invented.
	uam::AcpSessionState* const captured = inert.get();
	fixture.app.acp_sessions.push_back(std::move(inert));
	const auto require_inert = [&]()
	{
		UAM_ASSERT_EQ(fixture.app.acp_sessions.size(), std::size_t{1});
		const auto& session = *fixture.app.acp_sessions.front();
		UAM_ASSERT(&session == captured);
		UAM_ASSERT(!session.running && session.processing && !session.managed_launch_attempted);
		UAM_ASSERT(session.session_id.empty() && session.codex_thread_id.empty() && session.codex_turn_id.empty());
		UAM_ASSERT(session.last_process_id.empty() && session.process_execution_host_id.empty());
		UAM_ASSERT(!session.stdin_writer && !session.uam_control_relay && !session.opencode_native_companion);
		UAM_ASSERT(!session.local_stop_pending && !session.remote_stop_pending && !session.remote_stop_unconfirmed);
		UAM_ASSERT(!session.managed_initial_owner && !session.managed_parent_continuation);
		UAM_ASSERT(!session.pending_local_launch && !session.pending_agent_input && !session.worktree_launch_pending);
		UAM_ASSERT(session.queued_user_prompts.empty() && session.queued_prompt.empty() && session.prompt_request_id == 0);
#if defined(_WIN32)
		UAM_ASSERT(session.stdin_write == INVALID_HANDLE_VALUE && session.stdout_read == INVALID_HANDLE_VALUE && session.stderr_read == INVALID_HANDLE_VALUE);
		UAM_ASSERT(session.process_info.hProcess == INVALID_HANDLE_VALUE && session.process_info.hThread == INVALID_HANDLE_VALUE);
		UAM_ASSERT(session.process_info.dwProcessId == 0 && session.process_info.dwThreadId == 0 && session.job_object == nullptr);
#else
		UAM_ASSERT(session.stdin_write_fd == -1 && session.stdout_read_fd == -1 && session.stderr_read_fd == -1);
		UAM_ASSERT(session.child_pid == -1 && session.watchdog_pid == -1);
#endif
		UAM_ASSERT(fixture.app.queued_agent_run_ids.empty() && fixture.app.pending_agent_run_cancellation_ids.empty());
		UAM_ASSERT(fixture.app.managed_initial_mentions.empty() && fixture.app.managed_initial_runtime_owners.empty() && fixture.app.managed_followups.empty());
		UAM_ASSERT(fixture.app.branch_preparations.empty() && fixture.app.local_acp_launch_tasks.empty() && fixture.app.agent_input_preparation_tasks.empty());
		UAM_ASSERT(fixture.app.pending_acp_remote_stops.empty() && fixture.app.acp_process_stop_tasks.empty());
		UAM_ASSERT(fixture.app.remote_context_tasks.empty() && fixture.app.memory_recall_tasks.empty() && fixture.app.claude_input_tasks.empty());
	};
	require_inert();
	UAM_ASSERT_EQ(run.status, std::string("running"));
	UAM_ASSERT(!run.root_result_delivered && run.root_result_delivery_attempts == 0);
	// Exactly one ordinary scheduler pass; no runtime polling, transport or cleanup helpers.
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, deadline);
	// These are the intended baseline RED assertions, after genuine saved-data prerequisites above.
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT(fixture.app.agent_runs.front().finished_at.empty());
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().finished_at_epoch_ms, int64_t{0});
	UAM_ASSERT(!fixture.app.agent_runs.front().root_result_delivered);
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().root_result_delivery_attempts, 0);
	UAM_ASSERT(fixture.app.agent_run_deadline_steady_ms.contains(run_id));
	UAM_ASSERT_EQ(fixture.app.chats.size(), chat_count);
	UAM_ASSERT_EQ(fixture.app.chats.front().id, root_id);
	UAM_ASSERT_EQ(fixture.app.chats.front().messages, root_messages);
	UAM_ASSERT_EQ(fixture.app.chats.back().id, transcript_id);
	UAM_ASSERT(fixture.app.chats.back().remote_turn_reconnect_pending);
	require_inert();
	const auto saved_after = uam::AgentRunLedger::LoadAll(fixture.app.data_root).runs;
	UAM_ASSERT_EQ(saved_after.size(), std::size_t{1});
	UAM_ASSERT_EQ(saved_after.front().status, std::string("running"));
	UAM_ASSERT(!saved_after.front().root_result_delivered && saved_after.front().root_result_delivery_attempts == 0);
	UAM_ASSERT(saved_after.front().finished_at.empty() && saved_after.front().finished_at_epoch_ms == 0);
	const auto root_after = ChatRepository::LoadLocalChat(fixture.app.data_root, root_id, true, nullptr, false);
	const auto transcript_after = ChatRepository::LoadLocalChat(fixture.app.data_root, transcript_id, true, nullptr, false);
	UAM_ASSERT(root_after && transcript_after);
	UAM_ASSERT_EQ(root_after->messages, root_messages);
	UAM_ASSERT_EQ(transcript_after->messages, transcript_before->messages);
	UAM_ASSERT(transcript_after->remote_turn_reconnect_pending);
}

namespace
{
	struct DeadlinePublicationDataFixture : ManagedControlFixture
	{
		std::string run_id, transcript_id;
		const std::string excerpt = "Retained deadline output.\nExact second line.";
		int64_t deadline = 0;
		explicit DeadlinePublicationDataFixture(bool disconnected = false)
		{
			ChatSession parent = ChatDomainService().CreateNewChat({}, "codex-cli", false);
			parent.id = "root";
			parent.branch_root_chat_id = parent.id;
			app.chats.front() = std::move(parent);
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			run_id = Add("root", {}, "running");
			auto& run = app.agent_runs.front();
			run.expected_turn_serial = 1;
			run.deliver_result_to_root_chat = true;
			deadline = run.deadline_at_epoch_ms;
			app.agent_run_deadline_steady_ms[run_id] = deadline;
			auto& transcript = app.chats.back();
			transcript_id = transcript.id;
			transcript.execution_host_id = disconnected ? "inert-disconnected-host" : "local";
			transcript.remote_turn_reconnect_pending = disconnected;
			ChatDomainService().AddMessage(transcript, MessageRole::Assistant, excerpt);
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, transcript));
			UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
			const auto loaded = ChatRepository::LoadLocalChat(app.data_root, "root", true, nullptr, false);
			UAM_ASSERT(loaded && loaded->messages_loaded);
			ChatSession comparable = *loaded;
			comparable.persisted_message_count = app.chats.front().persisted_message_count;
			comparable.persisted_messages_digest = app.chats.front().persisted_messages_digest;
			comparable.acp_queue_full_save_revision = app.chats.front().acp_queue_full_save_revision;
			UAM_ASSERT_EQ(ChatRepository::ChatMetadataFingerprint(app.data_root, comparable), ChatRepository::ChatMetadataFingerprint(app.data_root, app.chats.front()));
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = transcript_id;
			session->provider_id = run.provider_id;
			session->managed_agent_run_id = run_id;
			session->processing = disconnected;
			session->reconnect_pending = disconnected;
			session->recovering_remote_turn = disconnected;
			app.acp_sessions.push_back(std::move(session));
			RequireInert();
		}
		void RequireInert() const
		{
			UAM_ASSERT(app.pending_acp_remote_stops.empty() && app.acp_process_stop_tasks.empty());
			UAM_ASSERT(app.queued_agent_run_ids.empty() && app.managed_initial_mentions.empty() && app.managed_initial_runtime_owners.empty() && app.managed_followups.empty());
			UAM_ASSERT(app.local_acp_launch_tasks.empty() && app.agent_input_preparation_tasks.empty());
			for (const auto& session : app.acp_sessions)
			{
				UAM_ASSERT(session && !session->running && !session->managed_launch_attempted && !session->stdin_writer);
				UAM_ASSERT(session->session_id.empty() && session->last_process_id.empty() && session->process_execution_host_id.empty());
				UAM_ASSERT(!session->uam_control_relay && !session->managed_initial_owner && !session->managed_parent_continuation);
#if defined(_WIN32)
				UAM_ASSERT(session->stdin_write == INVALID_HANDLE_VALUE && session->stdout_read == INVALID_HANDLE_VALUE && session->stderr_read == INVALID_HANDLE_VALUE);
				UAM_ASSERT(session->process_info.hProcess == INVALID_HANDLE_VALUE && session->process_info.hThread == INVALID_HANDLE_VALUE && session->job_object == nullptr);
#else
				UAM_ASSERT(session->stdin_write_fd == -1 && session->stdout_read_fd == -1 && session->stderr_read_fd == -1 && session->child_pid == -1 && session->watchdog_pid == -1);
#endif
			}
		}
		void RequireDelivery() const
		{
			const auto& run = app.agent_runs.front();
			UAM_ASSERT_EQ(run.status, std::string("failed"));
			UAM_ASSERT_EQ(run.diagnostic_code, std::string("wall_clock_deadline_exceeded"));
			UAM_ASSERT_EQ(run.result_excerpt, excerpt);
			UAM_ASSERT(run.root_result_delivered && run.root_result_delivery_attempts == 1);
			UAM_ASSERT(!run.finished_at.empty() && run.finished_at_epoch_ms > 0);
			UAM_ASSERT(!app.agent_run_deadline_steady_ms.contains(run_id));
			UAM_ASSERT(app.acp_sessions.empty());
			UAM_ASSERT(!std::ranges::any_of(app.chats, [&](const ChatSession& chat) { return chat.id == transcript_id; }));
			const auto saved = uam::AgentRunLedger::LoadAllReadOnly(app.data_root);
			UAM_ASSERT(saved.errors.empty() && saved.runs.size() == 1);
			UAM_ASSERT_EQ(saved.runs.front().status, run.status);
			UAM_ASSERT_EQ(saved.runs.front().diagnostic_code, run.diagnostic_code);
			UAM_ASSERT_EQ(saved.runs.front().result_excerpt, excerpt);
			UAM_ASSERT(saved.runs.front().root_result_delivered);
			const auto root = ChatRepository::LoadLocalChat(app.data_root, "root", true, nullptr, false);
			UAM_ASSERT(root);
			int deliveries = 0;
			for (const auto& message : root->messages) for (const auto& tool : message.tool_calls)
			{
				if (tool.id != "uam-agent-result-" + run_id) continue;
				++deliveries;
				const auto result = nlohmann::json::parse(tool.result_text);
				UAM_ASSERT_EQ(result.at("result"), nlohmann::json(excerpt));
				UAM_ASSERT_EQ(result.at("diagnosticCode"), nlohmann::json("wall_clock_deadline_exceeded"));
			}
			UAM_ASSERT_EQ(deliveries, 1);
			RequireInert();
		}
	};
}

UAM_TEST(ManagedSubagentStoppedDeadlinePublishesExactExcerptOnceBeforeRetirement)
{
	DeadlinePublicationDataFixture fixture;
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, fixture.deadline));
	fixture.RequireDelivery();
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, fixture.deadline + 1);
	fixture.RequireDelivery();
}

UAM_TEST(ManagedSubagentDeadlineRetryFlagNeverBecomesUserCancellation)
{
	DeadlinePublicationDataFixture fixture(true);
	fixture.app.acp_sessions.front()->managed_cancellation_pending = true;
	fixture.app.pending_chat_save_at_by_chat_id[fixture.transcript_id] = 1.0;
	UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(fixture.app, fixture.deadline));
	UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.empty());
	fixture.app.pending_chat_save_at_by_chat_id.erase(fixture.transcript_id);
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, fixture.deadline + 1));
	UAM_ASSERT_EQ(fixture.app.acp_sessions.front()->stop_purpose, uam::AcpStopPurpose::Timeout);
	UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(fixture.app, fixture.deadline + 2));
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT(fixture.app.agent_runs.front().diagnostic_code.empty());
	UAM_ASSERT(!fixture.app.agent_runs.front().root_result_delivered && fixture.app.agent_runs.front().root_result_delivery_attempts == 0);
	UAM_ASSERT(fixture.app.pending_agent_run_cancellation_ids.empty());
	UAM_ASSERT(fixture.app.agent_run_deadline_steady_ms.contains(fixture.run_id));
	const auto saved = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
	UAM_ASSERT(saved.errors.empty() && saved.runs.size() == 1);
	UAM_ASSERT_EQ(saved.runs.front().status, std::string("running"));
	UAM_ASSERT(saved.runs.front().diagnostic_code.empty() && !saved.runs.front().root_result_delivered);
	fixture.RequireInert();
}

UAM_TEST(ManagedSubagentExpiredDeadlinePrecedesSubsequentlyObservedSettlement)
{
	DeadlinePublicationDataFixture fixture;
	fixture.app.acp_sessions.front()->last_settled_turn_serial = 1;
	fixture.app.acp_sessions.front()->last_turn_outcome = "completed";
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, fixture.deadline));
	fixture.RequireDelivery();
}

UAM_TEST(ManagedSubagentDeadlineTerminalSaveRefusalRetainsExcerptAndRuntimeForRetry)
{
	DeadlinePublicationDataFixture fixture;
	const auto primary = fixture.app.data_root / "agent-runs" / (fixture.run_id + ".json");
	const auto held = std::filesystem::path(primary.string() + ".private-held");
	struct RestorePrivateLedger
	{
		std::filesystem::path primary, held;
		bool active = false;
		bool Restore() noexcept
		{
			if (!active) return true;
			std::error_code error;
			std::filesystem::remove_all(primary, error);
			if (error) return false;
			std::filesystem::rename(held, primary, error);
			if (error) return false;
			active = false;
			return true;
		}
		~RestorePrivateLedger() { (void)Restore(); }
	} restore{primary, held};
	std::filesystem::rename(primary, held);
	restore.active = true;
	UAM_ASSERT(std::filesystem::create_directory(primary));
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, fixture.deadline);
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().result_excerpt, fixture.excerpt);
	UAM_ASSERT(!fixture.app.agent_runs.front().root_result_delivered && fixture.app.agent_runs.front().root_result_delivery_attempts == 0);
	UAM_ASSERT(fixture.app.agent_run_deadline_steady_ms.contains(fixture.run_id));
	UAM_ASSERT_EQ(fixture.app.acp_sessions.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.app.chats.back().id, fixture.transcript_id);
	UAM_ASSERT_EQ(fixture.app.acp_sessions.front()->lifecycle_state, std::string("stopped"));
	fixture.RequireInert();
	UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(fixture.app, fixture.deadline + 1));
	UAM_ASSERT(restore.Restore());
	const auto before_retry = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
	UAM_ASSERT(before_retry.errors.empty() && before_retry.runs.size() == 1);
	UAM_ASSERT_EQ(before_retry.runs.front().status, std::string("running"));
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, fixture.deadline + 2));
	fixture.RequireDelivery();
}

// DATA pending-task evidence only; there is deliberately no worker or owned OS process.
UAM_TEST(ManagedSubagentDeadlineDataPendingStopTaskPreventsTerminalPublication)
{
	DeadlinePublicationDataFixture fixture;
	fixture.RequireInert();
	const auto root_messages = fixture.app.chats.front().messages;
	auto unfinished = std::make_shared<std::atomic<bool>>(false);
	uam::AsyncAcpProcessStopTask pending;
	pending.chat_id = fixture.transcript_id;
	pending.finished = unfinished;
	// Default purpose models an earlier ordinary Stop; no completion/result is fabricated.
	UAM_ASSERT(!pending.worker && !pending.owned_process && !pending.result);
	fixture.app.acp_process_stop_tasks.push_back(std::move(pending));
	struct RetireOnlyInertFixtureTask
	{
		uam::AppState& app;
		std::shared_ptr<std::atomic<bool>> marker;
		void Retire()
		{
			std::erase_if(app.acp_process_stop_tasks, [&](const auto& task)
			{ return task.finished == marker && !task.worker && !task.owned_process && !task.result; });
		}
		~RetireOnlyInertFixtureTask() { Retire(); }
	} cleanup{fixture.app, unfinished};
	UAM_ASSERT(!fixture.app.acp_sessions.front()->running);
	UAM_ASSERT(!fixture.app.acp_sessions.front()->local_stop_pending);
	UAM_ASSERT(uam::AcpStopInProgress(fixture.app, fixture.transcript_id));
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, fixture.deadline);
	UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("running"));
	UAM_ASSERT(!fixture.app.agent_runs.front().root_result_delivered && fixture.app.agent_runs.front().root_result_delivery_attempts == 0);
	UAM_ASSERT(fixture.app.agent_run_deadline_steady_ms.contains(fixture.run_id));
	UAM_ASSERT_EQ(fixture.app.acp_sessions.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.app.acp_sessions.front()->stop_purpose, uam::AcpStopPurpose::Timeout);
	UAM_ASSERT_EQ(fixture.app.chats.back().id, fixture.transcript_id);
	UAM_ASSERT_EQ(fixture.app.chats.front().messages, root_messages);
	UAM_ASSERT(uam::AcpStopInProgress(fixture.app, fixture.transcript_id));
	UAM_ASSERT_EQ(fixture.app.acp_process_stop_tasks.size(), std::size_t{1});
	UAM_ASSERT(fixture.app.acp_process_stop_tasks.front().finished == unfinished);
	UAM_ASSERT(!unfinished->load());
	UAM_ASSERT(!fixture.app.acp_process_stop_tasks.front().worker && !fixture.app.acp_process_stop_tasks.front().owned_process);
	UAM_ASSERT(fixture.app.pending_acp_remote_stops.empty());
	const auto saved = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
	UAM_ASSERT(saved.errors.empty() && saved.runs.size() == 1);
	UAM_ASSERT_EQ(saved.runs.front().status, std::string("running"));
	UAM_ASSERT(!saved.runs.front().root_result_delivered && saved.runs.front().root_result_delivery_attempts == 0);
	const auto root = ChatRepository::LoadLocalChat(fixture.app.data_root, "root", true, nullptr, false);
	UAM_ASSERT(root);
	UAM_ASSERT_EQ(root->messages, root_messages);
	cleanup.Retire(); // Remove only the synthetic inert record; this is not wait/reap evidence.
	fixture.RequireInert();
}

// Subagent stability regressions: every queued, running or undelivered state must reach a terminal outcome.
namespace
{
	template <class Predicate> bool PumpScheduler(uam::AppState& app, Predicate done, int seconds = 30)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		while (!done() && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::PollAllAcpSessions(app);
			(void)uam::AgentRunScheduler::Poll(app);
			(void)uam::FlushPendingChatSaves(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return done();
	}

	std::size_t ResultCards(const ChatSession& chat, const std::string& run_id)
	{
		std::size_t count = 0;
		for (const Message& row : chat.messages)
			count += std::ranges::count(row.tool_calls, "uam-agent-result-" + run_id, &ToolCall::id);
		return count;
	}

	AgentRun SavedRun(const std::filesystem::path& data_root, const std::string& run_id)
	{
		const auto ledger = uam::AgentRunLedger::LoadAllReadOnly(data_root);
		const auto found = std::ranges::find(ledger.runs, run_id, &AgentRun::id);
		UAM_ASSERT(found != ledger.runs.end());
		return *found;
	}

	/// A real "@agent task" request from a visible root chat. No provider process is ever started:
	/// four unrelated running runs hold every execution slot, so the new run stays queued and owned.
	struct InitialMentionFixture
	{
		TempDir temp{"uam-initial-mention-stability"};
		uam::AppState app;
		std::string root_id;
		const std::string agent = "stability-worker";

		explicit InitialMentionFixture(int busy_slots = 4)
		{
			app.data_root = temp.root / "data";
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
			// Never an installed CLI: a launch that is reached fails on its own.
			app.provider_profiles.front().interactive_command = (temp.root / "missing-provider-cli").string();
			std::filesystem::create_directories(temp.root / "workspace");
			uam::AgentDefinition definition;
			definition.id = agent;
			definition.description = "Stability regression worker";
			definition.mode = "subagent";
			definition.workspace_access = "read";
			definition.instructions = "Inspect only the fixture.";
			std::string error;
			UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(app.data_root, definition, &error));
			ChatSession root = ChatDomainService().CreateNewChat({}, "codex-cli");
			root_id = root.id;
			root.execution_host_id = "local";
			root.routing_mode = "explicit";
			root.workspace_directory = (temp.root / "workspace").string();
			root.model_id = "fixture-model";
			ChatDomainService().AddMessage(root, MessageRole::User, "Earlier authored parent request.");
			app.chats.push_back(std::move(root));
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
			for (int index = 0; index < busy_slots; ++index)
			{
				AgentRun busy;
				busy.id = uam::AgentRunLedger::NewRunId();
				busy.root_chat_id = "unrelated-root";
				busy.transcript_chat_id = "unrelated-transcript-" + std::to_string(index);
				busy.status = "running";
				app.agent_runs.push_back(std::move(busy));
			}
		}

		~InitialMentionFixture()
		{
			(void)uam::AgentRunScheduler::QuiesceInitialForShutdown(app);
			uam::FastStopAcpSessionsForExit(app);
		}

		ChatSession& Root()
		{
			auto* root = ChatDomainService().FindChatById(app, root_id);
			UAM_ASSERT(root);
			return *root;
		}

		AgentRun* LiveRun(const std::string& run_id)
		{
			const auto found = std::ranges::find(app.agent_runs, run_id, &AgentRun::id);
			return found == app.agent_runs.end() ? nullptr : &*found;
		}

		std::string Begin(const std::string& task, const std::function<bool(ChatPublicationFile, uam::io::AtomicWriteStage)>& parent_hook = {}, bool stays_queued = true)
		{
			auto result = std::make_shared<std::optional<uam::ManagedInitialMentionResult>>();
			std::string error;
			UAM_ASSERT_EQ(uam::AgentRunScheduler::TryBeginInitialMention(app, root_id, "@" + agent + " " + task,
			                  [result](const uam::ManagedInitialMentionResult& value) { *result = value; return true; }, &error, {}, parent_hook),
			              uam::ManagedInitialMentionAdmission::Pending);
			UAM_ASSERT(PumpScheduler(app, [&] { return result->has_value() && (!stays_queued || app.managed_initial_mentions.empty()); }));
			UAM_ASSERT((*result)->input_recorded);
			UAM_ASSERT_EQ((*result)->delegation_state, uam::ManagedInitialDelegationState::Committed);
			const std::string run_id = (*result)->run_id;
			UAM_ASSERT(app.managed_initial_runtime_owners.contains(run_id));
			if (!stays_queued) return run_id;
			UAM_ASSERT(LiveRun(run_id) && LiveRun(run_id)->status == "queued");
			UAM_ASSERT_EQ(SavedRun(app.data_root, run_id).status, std::string("queued"));
			return run_id;
		}

		void Cancel(const std::string& run_id)
		{
			std::string error;
			(void)uam::AgentRunScheduler::CancelTree(app, run_id, &error); // Accepted; the terminal record follows on later polls.
			UAM_ASSERT(PumpScheduler(app, [&] { return SavedRun(app.data_root, run_id).status == "cancelled"; }));
		}
	};

	/// A later process over the same data root, following the application's startup order:
	/// load, prune, interrupt what a previous process left unfinished, then queue owed result cards.
	struct RestartedApp
	{
		uam::AppState app;
		std::vector<std::string> errors;
		std::size_t inert_records = 0;

		RestartedApp(const std::filesystem::path& data_root, const uam::AppState& before, const std::string& root_id)
		{
			app.data_root = data_root;
			app.settings = before.settings;
			app.provider_profiles = before.provider_profiles;
			auto root = ChatRepository::LoadLocalChat(app.data_root, root_id, false);
			UAM_ASSERT(root.has_value());
			if (!root->metadata_incarnation) root->metadata_incarnation = std::make_shared<const std::uint8_t>(0);
			app.chats.push_back(std::move(*root));
			auto loaded = uam::AgentRunLedger::LoadAll(app.data_root);
			UAM_ASSERT(loaded.runs.empty()); // Version-2 records never enter runtime admission.
			inert_records = loaded.inert_managed.size();
			(void)uam::AgentRunLedger::PruneExpired(app.data_root, loaded, &errors);
			(void)uam::AgentRunLedger::MarkNonterminalInterrupted(app.data_root, &loaded.orphans, "manager_restarted", &errors);
			auto owed = uam::AgentRunLedger::InterruptManagedRecords(app.data_root, std::move(loaded.inert_managed), "manager_restarted", &errors);
			app.managed_result_recoveries.assign(owed.begin(), owed.end());
		}

		~RestartedApp()
		{
			(void)uam::AgentRunScheduler::QuiesceInitialForShutdown(app);
			uam::FastStopAcpSessionsForExit(app);
		}
	};

	void AgeFile(const std::filesystem::path& path, int days)
	{
		std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * days));
	}
}

UAM_TEST(InitialMentionChatStartsWithTheMemoryLevelOfItsRootChat)
{
	InitialMentionFixture fixture;
	fixture.app.settings.memory_level_default = "strict";
	fixture.Root().memory_level = "off";
	fixture.Root().memory_enabled = false;
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Root()));
	const std::string run_id = fixture.Begin("inspect the fixture");
	const AgentRun* run = fixture.LiveRun(run_id);
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, run->transcript_chat_id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(saved->memory_level, std::string("off"));
	UAM_ASSERT(!saved->memory_enabled);
	const ChatSession* child = ChatDomainService().FindChatById(fixture.app, run->transcript_chat_id);
	if (child != nullptr) UAM_ASSERT_EQ(child->memory_level, std::string("off"));
	fixture.Cancel(run_id);
}

UAM_TEST(ManagedInitialOwnerThatLosesOwnershipEndsItsRunAndFreesItsSlot)
{
	InitialMentionFixture fixture;
	const std::string run_id = fixture.Begin("Stay queued until the parent changes.");
	// The parent becomes read-only under the queued child: its owner can never start or publish again.
	fixture.Root().imported_read_only = true;
	UAM_ASSERT(PumpScheduler(fixture.app, [&] { return !fixture.app.managed_initial_runtime_owners.contains(run_id); }, 10));
	const AgentRun* run = fixture.LiveRun(run_id);
	UAM_ASSERT(run != nullptr);
	UAM_ASSERT_EQ(run->status, std::string("failed"));
	UAM_ASSERT_EQ(run->diagnostic_code, std::string("initial_ownership_changed"));
	// The saved record carries the same outcome, so the next start has nothing left to close a second way.
	const AgentRun saved = SavedRun(fixture.app.data_root, run_id);
	UAM_ASSERT_EQ(saved.status, std::string("failed"));
	UAM_ASSERT_EQ(saved.diagnostic_code, std::string("initial_ownership_changed"));
	UAM_ASSERT(saved.managed_continuation->turns.back().status == uam::ManagedRunTurnStatus::Failed);
	// Nothing nonterminal is left to hold a running slot or refuse deleting the parent.
	UAM_ASSERT(std::ranges::none_of(fixture.app.agent_runs, [&](const AgentRun& candidate)
	    { return candidate.root_chat_id == fixture.root_id && candidate.status != "failed"; }));
	UAM_ASSERT(std::ranges::find(fixture.app.queued_agent_run_ids, run_id) == fixture.app.queued_agent_run_ids.end());
	UAM_ASSERT(!fixture.app.pending_agent_run_cancellation_ids.contains(run_id));
	UAM_ASSERT(!uam::AgentRunScheduler::HasPendingInitialMention(fixture.app, fixture.root_id));
}

UAM_TEST(ManagedInitialRunWithALongDamagedErrorIsStillSavedAsFailed)
{
	// The report below only counts while a provider process exists, so a waiting stand-in replaces any installed Codex.
	TempDir provider("uam-initial-mention-codex");
#if defined(_WIN32)
	const std::filesystem::path shim = provider.root / "codex.cmd";
	UAM_ASSERT(uam::io::WriteTextFile(shim, "@echo off\r\nmore > NUL\r\n"));
	const char path_separator = ';';
#else
	const std::filesystem::path shim = provider.root / "codex";
	UAM_ASSERT(uam::io::WriteTextFile(shim, "#!/bin/sh\ncat >/dev/null\n"));
	std::error_code permissions_error;
	std::filesystem::permissions(shim, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, permissions_error);
	UAM_ASSERT(!permissions_error);
	const char path_separator = ':';
#endif
	const char* existing_path = std::getenv("PATH");
	ScopedEnvVar scoped_path("PATH", provider.root.string() + (existing_path == nullptr ? "" : (std::string(1, path_separator) + existing_path)));
	InitialMentionFixture fixture(3);
	const std::string run_id = fixture.Begin("Fail with a very long provider error.", {}, false);
	const std::string transcript_id = fixture.LiveRun(run_id)->transcript_chat_id;
	const std::string error = "Provider failed: " + std::string(1, '\0') + "\xff" + std::string(5U * 1024U, 'x');
	UAM_ASSERT(PumpScheduler(fixture.app, [&]
	{
		// The turn fails as soon as its provider process exists; before that the report is ignored.
		if (uam::AcpSessionState* session = uam::FindAcpSessionForChat(fixture.app, transcript_id))
			uam::AgentRunScheduler::InitialTurnSettled(*session, "failed", error);
		return SavedRun(fixture.app.data_root, run_id).status == "failed";
	}));
	const AgentRun saved = SavedRun(fixture.app.data_root, run_id);
	UAM_ASSERT(saved.diagnostic.starts_with("Provider failed: \xEF\xBF\xBDxxx"));
	UAM_ASSERT(saved.diagnostic.size() <= 4096U && saved.diagnostic.find('\0') == std::string::npos);
}

UAM_TEST(ManagedInitialTerminalResultIsDeliveredExactlyOnceAfterRestart)
{
	InitialMentionFixture fixture;
	const std::string run_id = fixture.Begin("Finish while the parent is busy.");
	// The child ends while its parent is busy, so the result card waits; then the app goes away.
	fixture.app.worktree_operation_chat_ids.insert(fixture.root_id);
	fixture.Cancel(run_id);
	const auto ledger_path = fixture.app.data_root / "agent-runs" / (run_id + ".json");
	const std::string undelivered_record = uam::io::ReadTextFile(ledger_path);
	UAM_ASSERT(!SavedRun(fixture.app.data_root, run_id).root_result_delivered);
	const auto before = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id);
	UAM_ASSERT(before && ResultCards(*before, run_id) == 0);
	{
		RestartedApp restarted(fixture.app.data_root, fixture.app, fixture.root_id);
		UAM_ASSERT_EQ(restarted.inert_records, std::size_t{1});
		UAM_ASSERT_EQ(restarted.app.managed_result_recoveries.size(), std::size_t{1});
		UAM_ASSERT(PumpScheduler(restarted.app, [&] { return SavedRun(restarted.app.data_root, run_id).root_result_delivered; }));
		UAM_ASSERT(restarted.app.managed_result_recoveries.empty());
		const auto saved = ChatRepository::LoadLocalChat(restarted.app.data_root, fixture.root_id);
		UAM_ASSERT(saved && ResultCards(*saved, run_id) == 1);
		UAM_ASSERT_EQ(ResultCards(*ChatDomainService().FindChatById(restarted.app, fixture.root_id), run_id), std::size_t{1});
		UAM_ASSERT_EQ(saved->messages.size(), before->messages.size() + 1);
		UAM_ASSERT(std::equal(before->messages.begin(), before->messages.end(), saved->messages.begin()));
		UAM_ASSERT_EQ(SavedRun(restarted.app.data_root, run_id).status, std::string("cancelled"));
	}
	{
		// A delivered record owes nothing on the next start.
		RestartedApp again(fixture.app.data_root, fixture.app, fixture.root_id);
		UAM_ASSERT(again.app.managed_result_recoveries.empty());
	}
	// A crash after the card was saved but before its receipt: the card is found, never written twice.
	UAM_ASSERT(uam::io::WriteTextFile(ledger_path, undelivered_record));
	UAM_ASSERT(!SavedRun(fixture.app.data_root, run_id).root_result_delivered);
	{
		RestartedApp crashed(fixture.app.data_root, fixture.app, fixture.root_id);
		UAM_ASSERT_EQ(crashed.app.managed_result_recoveries.size(), std::size_t{1});
		UAM_ASSERT(PumpScheduler(crashed.app, [&] { return SavedRun(crashed.app.data_root, run_id).root_result_delivered; }));
		const auto saved = ChatRepository::LoadLocalChat(crashed.app.data_root, fixture.root_id);
		UAM_ASSERT(saved && ResultCards(*saved, run_id) == 1);
		UAM_ASSERT_EQ(saved->messages.size(), before->messages.size() + 1);
	}
}

UAM_TEST(ManagedInitialRecordLeftUnfinishedByACrashIsInterruptedAtStartup)
{
	for (const bool stale : {false, true})
	{
		InitialMentionFixture fixture;
		const std::string run_id = fixture.Begin("Still queued when the process dies.");
		const auto ledger_path = fixture.app.data_root / "agent-runs" / (run_id + ".json");
		const auto before = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id);
		UAM_ASSERT(before.has_value());
		if (stale) AgeFile(ledger_path, 8);
		RestartedApp restarted(fixture.app.data_root, fixture.app, fixture.root_id);
		UAM_ASSERT_EQ(restarted.inert_records, std::size_t{1});
		const AgentRun saved = SavedRun(restarted.app.data_root, run_id);
		UAM_ASSERT_EQ(saved.status, std::string("interrupted"));
		UAM_ASSERT_EQ(saved.diagnostic_code, std::string("manager_restarted"));
		UAM_ASSERT(saved.finished_at_epoch_ms > 0 && saved.managed_continuation);
		UAM_ASSERT(saved.managed_continuation->turns.back().status == uam::ManagedRunTurnStatus::Interrupted);
		UAM_ASSERT(restarted.app.agent_runs.empty() && restarted.app.queued_agent_run_ids.empty()); // Never relaunched.
		// Only a recent run reports into its parent; an old leftover is closed without touching the conversation.
		UAM_ASSERT_EQ(restarted.app.managed_result_recoveries.size(), static_cast<std::size_t>(stale ? 0 : 1));
		if (!stale)
			UAM_ASSERT(PumpScheduler(restarted.app, [&] { return SavedRun(restarted.app.data_root, run_id).root_result_delivered; }));
		for (int index = 0; index < 20; ++index) (void)uam::AgentRunScheduler::Poll(restarted.app);
		const auto after = ChatRepository::LoadLocalChat(restarted.app.data_root, fixture.root_id);
		UAM_ASSERT(after && ResultCards(*after, run_id) == static_cast<std::size_t>(stale ? 0 : 1));
		UAM_ASSERT_EQ(after->messages.size(), before->messages.size() + static_cast<std::size_t>(stale ? 0 : 1));
		UAM_ASSERT(restarted.app.acp_sessions.empty());
	}
}

UAM_TEST(ManagedInitialUnconfirmedParentResultStopsBlockingTheParentAfterBoundedRetries)
{
	InitialMentionFixture fixture;
	auto faults = std::make_shared<int>(0);
	const std::string run_id = fixture.Begin("Cancel me so one result publication is attempted.",
	    [faults](ChatPublicationFile file, uam::io::AtomicWriteStage stage)
	    {
		    if (file != ChatPublicationFile::Primary || stage != uam::io::AtomicWriteStage::AfterReplaceBeforeDirectorySync) return true;
		    ++*faults;
		    return false;
	    });
	fixture.Cancel(run_id);
	UAM_ASSERT(PumpScheduler(fixture.app, [&] { return *faults == 1 && uam::AgentRunScheduler::HasUnconfirmedInitialRootPublication(fixture.app, fixture.Root()); }));
	UAM_ASSERT(uam::AgentRunScheduler::HasPendingInitialMention(fixture.app, fixture.root_id)); // Send is refused here.
	// The publication can never be confirmed while the parent stays busy with unrelated work.
	fixture.app.worktree_operation_chat_ids.insert(fixture.root_id);
	UAM_ASSERT(PumpScheduler(fixture.app, [&] { return !uam::AgentRunScheduler::HasUnconfirmedInitialRootPublication(fixture.app, fixture.Root()); }, 30));
	UAM_ASSERT(!fixture.app.status_line.empty()); // The give-up is reported, not silent.
	// Once the parent is free again the run retires instead of holding its owner and child chat forever.
	fixture.app.worktree_operation_chat_ids.erase(fixture.root_id);
	UAM_ASSERT(PumpScheduler(fixture.app, [&] { return fixture.app.managed_initial_runtime_owners.empty(); }, 30));
	UAM_ASSERT(!uam::AgentRunScheduler::HasPendingInitialMention(fixture.app, fixture.root_id));
	UAM_ASSERT(fixture.app.acp_sessions.empty());
	UAM_ASSERT_EQ(SavedRun(fixture.app.data_root, run_id).status, std::string("cancelled"));
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id);
	UAM_ASSERT(saved && ResultCards(*saved, run_id) <= 1);
}

UAM_TEST(AgentRunQueueFailsInvalidRoutingAndBoundsRoutingWaits)
{
	const int64_t now = uam::time::SystemEpochMillisecondsNow();
	const int64_t limit = 30LL * 60LL * 1000LL;
	{
		// No provider profile can serve this automatically routed child. A brief invalid snapshot is tolerated;
		// one that persists for five seconds fails the run instead of leaving it queued forever.
		ManagedControlFixture fixture;
		const std::string run_id = fixture.Add();
		fixture.app.chats.back().routing_mode = "automatic";
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, now);
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, now + 4000);
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("queued"));
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, now + 5000);
		const AgentRun& run = fixture.app.agent_runs.front();
		UAM_ASSERT_EQ(run.status, std::string("failed"));
		UAM_ASSERT_EQ(run.diagnostic_code, std::string("routing_invalid"));
		UAM_ASSERT(fixture.app.queued_agent_run_ids.empty());
		UAM_ASSERT_EQ(uam::AgentRunLedger::LoadAll(fixture.app.data_root).runs.front().status, std::string("failed"));
	}
	{
		ManagedControlFixture fixture;
		const std::string run_id = fixture.Add();
		fixture.app.chats.back().routing_mode = "automatic";
		fixture.app.execution_routing_restored_unresolved_chat_ids.insert(fixture.app.chats.back().id);
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, now);
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("queued"));
		// An unchanged wait is not a state change on every tick.
		UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(fixture.app, now + 1000));
		UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(fixture.app, now + 2000));
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("queued"));
		UAM_ASSERT_EQ(fixture.app.queued_agent_run_ids.size(), std::size_t{1});
		// Time spent queued behind four running agents is not routing wait: the limit restarts afterwards.
		for (int index = 0; index < 4; ++index)
		{
			AgentRun busy;
			busy.id = "busy-" + std::to_string(index);
			busy.root_chat_id = "unrelated-root";
			busy.transcript_chat_id = "unrelated-transcript-" + std::to_string(index);
			busy.status = "running";
			fixture.app.agent_runs.push_back(std::move(busy));
		}
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, now + 3000);
		std::erase_if(fixture.app.agent_runs, [](const AgentRun& candidate) { return candidate.root_chat_id == "unrelated-root"; });
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, now + limit + 1);
		UAM_ASSERT_EQ(fixture.app.agent_runs.front().status, std::string("queued"));
		// Continuous waiting is bounded and ends with the reason the user was shown.
		UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, now + 2 * limit + 1));
		const AgentRun& run = fixture.app.agent_runs.front();
		UAM_ASSERT_EQ(run.status, std::string("failed"));
		UAM_ASSERT_EQ(run.diagnostic_code, std::string("routing_wait_timeout"));
		UAM_ASSERT(run.diagnostic.find("previous run may still be active") != std::string::npos);
		UAM_ASSERT(fixture.app.queued_agent_run_ids.empty());
	}
}

UAM_TEST(AgentRunResultDeliveryBacksOffUntilTheParentChanges)
{
	TempDir temp("uam-agent-result-backoff");
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession root = ChatDomainService().CreateNewChat({}, "codex-cli");
	const std::string root_id = root.id;
	ChatDomainService().AddMessage(root, MessageRole::User, "Delegate and keep working.");
	app.chats.push_back(std::move(root));
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	AgentRun run;
	run.id = uam::AgentRunLedger::NewRunId();
	run.root_chat_id = root_id;
	run.transcript_chat_id = "retired-transcript";
	run.agent_id = "worker";
	run.provider_id = "codex-cli";
	run.definition_snapshot = "PRIVATE-DEFINITION";
	run.task = "Inspect the fixture.";
	run.effective_workspace_access = "read";
	run.status = "completed";
	run.depth = 1;
	run.created_at = run.updated_at = run.finished_at = "2026-11-10 10:00:00";
	run.result_delivery_id = run.id;
	run.deliver_result_to_root_chat = true;
	run.result_excerpt = "Child result.";
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
	app.agent_runs.push_back(run);
	const auto delivered = [&] { return app.agent_runs.front().root_result_delivered; };
	// The parent is still streaming: memory is ahead of its saved history.
	ChatDomainService().AddMessage(app.chats.front(), MessageRole::Assistant, "Unsaved streaming answer.");
	const int64_t now = uam::time::SystemEpochMillisecondsNow();
	(void)uam::AgentRunScheduler::PollAtForTests(app, now);
	UAM_ASSERT(!delivered() && app.agent_runs.front().root_result_delivery_attempts == 0);
	// The whole-parent comparison is deferred for two seconds unless the parent changes on either side.
	UAM_ASSERT(app.agent_result_retry_steady_ms.contains(run.id));
	UAM_ASSERT_EQ(app.agent_result_retry_steady_ms.at(run.id).retry_at_steady_ms, now + 2000);
	UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(app, now + 1));
	UAM_ASSERT(!uam::AgentRunScheduler::PollAtForTests(app, now + 500));
	UAM_ASSERT_EQ(app.agent_result_retry_steady_ms.at(run.id).retry_at_steady_ms, now + 2000);
	// The parent's save lands: the card follows on the very next tick, not two seconds later.
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(app, now + 501));
	UAM_ASSERT(delivered());
	UAM_ASSERT(app.agent_result_retry_steady_ms.empty());
	UAM_ASSERT_EQ(ResultCards(app.chats.front(), run.id), std::size_t{1});
	const auto saved = ChatRepository::LoadLocalChat(app.data_root, root_id);
	UAM_ASSERT(saved && ResultCards(*saved, run.id) == 1);
	(void)uam::AgentRunScheduler::PollAtForTests(app, now + 4000);
	UAM_ASSERT_EQ(ResultCards(app.chats.front(), run.id), std::size_t{1});
}

UAM_TEST(ManagedInitialOrphanKeepsItsSlotUntilItsStopIsConfirmed)
{
	InitialMentionFixture fixture(3);
	const std::string run_id = fixture.Begin("Start, then lose the parent while launching.", {}, false);
	const std::string transcript_id = fixture.LiveRun(run_id)->transcript_chat_id;
	// The fourth slot is this run's own: wait until its provider launch has begun.
	UAM_ASSERT(PumpScheduler(fixture.app, [&] { return uam::FindAcpSessionForChat(fixture.app, transcript_id) != nullptr; }));
	UAM_ASSERT_EQ(fixture.LiveRun(run_id)->status, std::string("running"));
	// A fifth agent waits for a slot.
	ChatSession other = ChatDomainService().CreateNewChat({}, "codex-cli");
	const std::string other_id = other.id;
	other.execution_host_id = "local";
	other.routing_mode = "explicit";
	other.workspace_directory = fixture.Root().workspace_directory;
	fixture.app.chats.push_back(std::move(other));
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.app.chats.back()));
	std::string fifth_id, error;
	UAM_ASSERT(uam::AgentRunScheduler::Enqueue(fixture.app, other_id, "", fixture.agent, "Wait for a free slot.", &fifth_id, &error));
	// The stop of the launching child is still unconfirmed when its parent is lost. DATA-only pending task: no worker or process.
	auto unfinished = std::make_shared<std::atomic<bool>>(false);
	uam::AsyncAcpProcessStopTask pending;
	pending.chat_id = transcript_id;
	pending.finished = unfinished;
	fixture.app.acp_process_stop_tasks.push_back(std::move(pending));
	const auto retire_pending = [&]
	{
		std::erase_if(fixture.app.acp_process_stop_tasks, [&](const auto& task) { return task.finished == unfinished && !task.worker && !task.owned_process && !task.result; });
	};
	fixture.Root().imported_read_only = true;
	const auto observe_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while (std::chrono::steady_clock::now() < observe_until)
	{
		(void)uam::PollAllAcpSessions(fixture.app);
		(void)uam::AgentRunScheduler::Poll(fixture.app);
		(void)uam::FlushPendingChatSaves(fixture.app);
		// Until the exit is confirmed the lost run keeps its slot, so no fifth provider process is started.
		if (fixture.LiveRun(run_id)->status != "running" || fixture.LiveRun(fifth_id)->status != "queued" || !fixture.app.managed_initial_runtime_owners.contains(run_id))
		{
			retire_pending();
			throw TestFailure("The orphaned run released its slot before its stop was confirmed.");
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	retire_pending();
	UAM_ASSERT(PumpScheduler(fixture.app, [&] { return !fixture.app.managed_initial_runtime_owners.contains(run_id); }));
	UAM_ASSERT_EQ(fixture.LiveRun(run_id)->status, std::string("failed"));
	UAM_ASSERT_EQ(SavedRun(fixture.app.data_root, run_id).status, std::string("failed"));
	UAM_ASSERT(!uam::FindAcpSessionForChat(fixture.app, transcript_id));
	// Only now is the slot free for the waiting agent.
	UAM_ASSERT(PumpScheduler(fixture.app, [&] { return fixture.LiveRun(fifth_id)->status != "queued"; }));
}

UAM_TEST(AgentRunStartupStopIsRequestedOnlyWhereTheSavedChildProvesOwnership)
{
	ManagedControlFixture fixture;
	auto remote = uam::execution_hosts::LocalHost();
	remote.id = "remote-a";
	fixture.app.settings.execution_hosts = {uam::execution_hosts::LocalHost(), remote};
	const auto child = [&](const std::string& host, bool process, const std::string& token)
	{
		const std::string run_id = fixture.Add("root", {}, "interrupted");
		ChatSession chat = fixture.app.chats.back();
		fixture.app.chats.pop_back(); // As after a restart: child chats are hidden, not live.
		chat.execution_host_id = host;
		chat.remote_process_exists = process;
		chat.remote_process_control_token = token;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
		return run_id;
	};
	const std::string proven = child("remote-a", true, "saved-control-token");
	const std::string no_token = child("remote-a", true, "");
	const std::string no_process = child("remote-a", false, "saved-control-token");
	const std::string local = child("local", true, "saved-control-token");
	const auto transcript = [&](const std::string& run_id) { return std::ranges::find(fixture.app.agent_runs, run_id, &AgentRun::id)->transcript_chat_id; };
	UAM_ASSERT_EQ(uam::AgentRunScheduler::RequestStartupStops(fixture.app, {proven, no_token, no_process, local}), std::size_t{1});
	// Only the child whose saved chat names its remote host and process control token is attached, and only to be stopped.
	const ChatSession* admitted = ChatDomainService().FindChatById(fixture.app, transcript(proven));
	UAM_ASSERT(admitted && admitted->remote_stop_cleanup_pending && admitted->agent_run_id == proven);
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, transcript(proven), false);
	UAM_ASSERT(saved && saved->remote_stop_cleanup_pending);
	for (const std::string& run_id : {no_token, no_process, local})
	{
		UAM_ASSERT(!ChatDomainService().FindChatById(fixture.app, transcript(run_id)));
		const auto untouched = ChatRepository::LoadLocalChat(fixture.app.data_root, transcript(run_id), false);
		UAM_ASSERT(untouched && !untouched->remote_stop_cleanup_pending);
	}
	UAM_ASSERT(fixture.app.acp_sessions.empty()); // Nothing is launched or killed here.
	UAM_ASSERT_EQ(std::ranges::find(fixture.app.agent_runs, proven, &AgentRun::id)->status, std::string("interrupted"));
	// Once the ordinary Stop path confirms the helper is gone, the child chat is hidden again.
	(void)uam::AgentRunScheduler::Poll(fixture.app);
	UAM_ASSERT(ChatDomainService().FindChatById(fixture.app, transcript(proven)));
	ChatSession* live = ChatDomainService().FindChatById(fixture.app, transcript(proven));
	live->remote_process_exists = false;
	live->remote_stop_cleanup_pending = false;
	(void)uam::AgentRunScheduler::Poll(fixture.app);
	UAM_ASSERT(!ChatDomainService().FindChatById(fixture.app, transcript(proven)));
	UAM_ASSERT(fixture.app.agent_startup_stop_deadline_steady_ms.empty());
}

UAM_TEST(AgentRunLedgerStartupPrunesExpiredTerminalRecordsAndKeepsLiveLineage)
{
	ManagedControlFixture fixture;
	const std::string expired = fixture.Add("root", {}, "completed");
	const std::string old_parent = fixture.Add("root", {}, "completed");
	const std::string recent_child = fixture.Add("root", old_parent, "failed");
	const std::string old_running = fixture.Add("root", {}, "running");
	const std::string recent = fixture.Add("root", {}, "cancelled");
	const auto path = [&](const std::string& id) { return fixture.app.data_root / "agent-runs" / (id + ".json"); };
	for (const std::string& id : {expired, old_parent, old_running}) AgeFile(path(id), 91);
	auto loaded = uam::AgentRunLedger::LoadAll(fixture.app.data_root);
	UAM_ASSERT(loaded.errors.empty());
	UAM_ASSERT_EQ(loaded.runs.size(), std::size_t{5});
	std::vector<std::string> errors;
	UAM_ASSERT_EQ(uam::AgentRunLedger::PruneExpired(fixture.app.data_root, loaded, &errors), std::size_t{1});
	UAM_ASSERT(errors.empty());
	UAM_ASSERT(!std::filesystem::exists(path(expired)) && !std::filesystem::exists(uam::io::MakeBackupPath(path(expired))));
	// A parent stays while a kept child names it; unfinished work is never pruned, only interrupted.
	for (const std::string& id : {old_parent, recent_child, old_running, recent}) UAM_ASSERT(std::filesystem::exists(path(id)));
	UAM_ASSERT_EQ(loaded.runs.size(), std::size_t{4});
	UAM_ASSERT(std::ranges::find(loaded.runs, expired, &AgentRun::id) == loaded.runs.end());
	const auto reloaded = uam::AgentRunLedger::LoadAll(fixture.app.data_root);
	UAM_ASSERT(reloaded.errors.empty());
	UAM_ASSERT_EQ(reloaded.runs.size(), std::size_t{4});
}

UAM_TEST(DelegatedChildOfAnAtAgentRunIsClosedAfterRestartAndExpiresWithItsParent)
{
	InitialMentionFixture fixture;
	const std::string parent = fixture.Begin("Delegate one child, then stop.");
	fixture.Cancel(parent);
	AgentRun child = SavedRun(fixture.app.data_root, parent);
	child.id = uam::AgentRunLedger::NewRunId();
	child.parent_run_id = parent;
	child.transcript_chat_id = "transcript-" + child.id;
	child.depth = 2;
	child.status = "running";
	child.finished_at.clear();
	child.finished_at_epoch_ms = 0;
	child.result_delivery_id = child.id;
	child.managed_continuation.reset();
	child.started_at_epoch_ms = 1792141320000LL;
	child.deadline_at_epoch_ms = child.started_at_epoch_ms + 1800000;
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, child));
	const auto path = [&](const std::string& id) { return fixture.app.data_root / "agent-runs" / (id + ".json"); };
	// The parent is past its expiry while the child was written recently.
	AgeFile(path(parent), 91);
	{
		RestartedApp restarted(fixture.app.data_root, fixture.app, fixture.root_id);
		UAM_ASSERT(restarted.app.agent_runs.empty()); // The child of an inert record is never admitted or relaunched.
	}
	UAM_ASSERT(std::filesystem::exists(path(parent)));
	const AgentRun closed = SavedRun(fixture.app.data_root, child.id);
	UAM_ASSERT_EQ(closed.status, std::string("interrupted"));
	UAM_ASSERT_EQ(closed.diagnostic_code, std::string("manager_restarted"));
	UAM_ASSERT(uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root).errors.empty());
	// Once both are old, both records go at the same start.
	for (const std::string& id : {parent, child.id}) AgeFile(path(id), 91);
	{
		RestartedApp restarted(fixture.app.data_root, fixture.app, fixture.root_id);
	}
	UAM_ASSERT(!std::filesystem::exists(path(parent)) && !std::filesystem::exists(path(child.id)));
}

UAM_TEST(AgentRunFilterTreatsAnOrphanAndItsInertParentAsOneFamily)
{
	uam::AgentRunLoadResult loaded;
	const auto run = [](const std::string& id, const std::string& parent) { AgentRun made; made.id = id; made.parent_run_id = parent; return made; };
	loaded.inert_managed = {run("hidden", ""), run("shown", "")};
	loaded.orphans = {run("hidden-child", "hidden"), run("shown-child", "shown")};
	uam::FilterInertAndOrphans(loaded, [](std::vector<AgentRun>& runs)
	{
		std::erase_if(runs, [](const AgentRun& item) { return item.id == "hidden" || item.parent_run_id == "hidden"; });
	});
	UAM_ASSERT_EQ(loaded.inert_managed.size(), std::size_t{1});
	UAM_ASSERT_EQ(loaded.inert_managed.front().id, std::string("shown"));
	UAM_ASSERT_EQ(loaded.orphans.size(), std::size_t{1});
	UAM_ASSERT_EQ(loaded.orphans.front().id, std::string("shown-child"));
}

UAM_TEST(AgentRunRecordWithoutItsParentLeavesOtherChatsUsableAndExpires)
{
	ManagedControlFixture fixture;
	const std::string gone = fixture.Add("other-root", {}, "completed");
	const std::string orphan = fixture.Add("other-root", gone, "running");
	const std::string kept = fixture.Add("root", {}, "completed");
	const auto path = [&](const std::string& id) { return fixture.app.data_root / "agent-runs" / (id + ".json"); };
	UAM_ASSERT(std::filesystem::remove(path(gone)));
	const auto inspected = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
	UAM_ASSERT(inspected.errors.empty());
	UAM_ASSERT_EQ(inspected.runs.size(), std::size_t{1});
	UAM_ASSERT_EQ(inspected.runs.front().id, kept);
	UAM_ASSERT_EQ(inspected.orphans.size(), std::size_t{1}); // Still reported to whoever checks what a chat owns.
	UAM_ASSERT_EQ(inspected.orphans.front().id, orphan);
	uam::ManagedSubagentSnapshot snapshot;
	UAM_ASSERT(uam::ManagedSubagentControlService::Capture(fixture.app, "root", &snapshot, nullptr));
	UAM_ASSERT(uam::ManagedSubagentControlService::ReadDetached(snapshot, false).ready);
	// Startup keeps it out of execution, closes it, and removes it once it is old.
	auto loaded = uam::AgentRunLedger::LoadAll(fixture.app.data_root);
	UAM_ASSERT_EQ(loaded.runs.size(), std::size_t{1});
	UAM_ASSERT_EQ(loaded.errors.size(), std::size_t{1});
	UAM_ASSERT_EQ(uam::AgentRunLedger::PruneExpired(fixture.app.data_root, loaded), std::size_t{0});
	UAM_ASSERT(uam::AgentRunLedger::MarkNonterminalInterrupted(fixture.app.data_root, &loaded.orphans, "manager_restarted"));
	AgeFile(path(orphan), 91);
	loaded = uam::AgentRunLedger::LoadAll(fixture.app.data_root);
	UAM_ASSERT_EQ(uam::AgentRunLedger::PruneExpired(fixture.app.data_root, loaded), std::size_t{1});
	UAM_ASSERT(!std::filesystem::exists(path(orphan)) && loaded.orphans.empty());
	UAM_ASSERT(std::filesystem::exists(path(kept)));
	// A real cycle is damage, not a leftover, and still makes the read incomplete.
	const std::string first = fixture.Add("other-root", {}, "completed");
	const std::string second = fixture.Add("other-root", first, "completed");
	AgentRun looped = SavedRun(fixture.app.data_root, first);
	looped.parent_run_id = second;
	looped.depth = 2;
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, looped));
	UAM_ASSERT(!uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root).errors.empty());
}

UAM_TEST(AgentRunSchedulerCapsOneParentAtHalfTheRunningSlotsAndKeepsItsQueueOrder)
{
	ManagedControlFixture fixture;
	// With a routing service, an agent whose provider is unknown is refused as invalid and stays queued, so the
	// provider exists. Never an installed CLI: a launch that is reached fails on its own.
	fixture.app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
	fixture.app.provider_profiles.front().interactive_command = (fixture.temp.root / "missing-provider-cli").string();
	// The chat "root" already has two agents running: half of the four running slots.
	const auto first_running = fixture.Add("root", {}, "running");
	(void)fixture.Add("root", {}, "running");
	const auto held_first = fixture.Add("root");
	const auto held_second = fixture.Add("root");
	// A running agent's own child counts against that agent's share, not the chat's.
	const auto child = fixture.Add("root", first_running);
	const auto other_parent = fixture.Add("other-root");
	// The held agent had earlier waited in the routing queue; held back by its parent's share, it gives that place up.
	fixture.app.execution_routing_service = std::make_shared<uam::ExecutionRoutingService>();
	uam::ExecutionRoutingCandidate host;
	host.host_id = "a";
	host.connection_identity = host.confirmed_connection_identity = "connection-a";
	host.provider_configuration_identity = host.confirmed_provider_configuration_identity = "provider-config";
	host.pool_enabled = host.provider_confirmed = host.runner_ready = host.runner_compatible = host.provider_supported = true;
	host.max_active_turns = 1;
	host.mappings.push_back({"local:/repo", "folder-a", "/mapped/repo"});
	uam::ExecutionRoutingRequest earlier;
	earlier.chat_id = std::ranges::find(fixture.app.agent_runs, held_first, &AgentRun::id)->transcript_chat_id;
	earlier.automatic_enabled = true;
	earlier.source_workspace_identity = "local:/repo";
	UAM_ASSERT_EQ(fixture.app.execution_routing_service->Admit(earlier, {host}, {{"busy", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(fixture.app.execution_routing_service->QueuedChatIds(), std::vector<std::string>{earlier.chat_id});
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1000);
	UAM_ASSERT(fixture.app.execution_routing_service->QueuedChatIds().empty());
	const auto status = [&](const std::string& id) { return std::ranges::find(fixture.app.agent_runs, id, &AgentRun::id)->status; };
	// Two free slots, but the chat's third and fourth agents wait; the slots go to agents of other parents.
	UAM_ASSERT_EQ(status(held_first), std::string("queued"));
	UAM_ASSERT_EQ(status(held_second), std::string("queued"));
	UAM_ASSERT(status(child) != "queued");
	UAM_ASSERT(status(other_parent) != "queued");
	// Held runs keep their places, first in, first out, rather than moving behind runs not yet visited.
	UAM_ASSERT_EQ(std::vector<std::string>(fixture.app.queued_agent_run_ids.begin(), fixture.app.queued_agent_run_ids.end()), (std::vector<std::string>{held_first, held_second}));
	UAM_ASSERT_EQ(std::ranges::count_if(fixture.app.agent_runs, [](const AgentRun& run) { return run.root_chat_id == "root" && run.parent_run_id.empty() && run.status == "running"; }), 2);
	// Once one of the chat's agents finishes, its oldest waiting agent is the next to start.
	fixture.app.agent_runs.front().status = "completed";
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1001);
	UAM_ASSERT(status(held_first) != "queued");
	UAM_ASSERT(std::ranges::find(fixture.app.queued_agent_run_ids, held_first) == fixture.app.queued_agent_run_ids.end());
	uam::FastStopAcpSessionsForExit(fixture.app);
}

UAM_TEST(ManagedSubagentRequestShowsInItsRootChatAndOnlyThatChatCanAnswerIt)
{
	ManagedControlFixture fixture;
	const std::string run_id = fixture.Add("root", {}, "running");
	const std::string child_id = "transcript-" + run_id;
	const auto chat = [&](const std::string& id) -> ChatSession& { return fixture.app.chats[static_cast<std::size_t>(std::ranges::find(fixture.app.chats, id, &ChatSession::id) - fixture.app.chats.begin())]; };
	const auto summary = [&](const std::string& id) { return uam::StateSerializer::SerializeChatSummary(fixture.app, chat(id)).at("acpSession"); };
	const auto status = [&] { return uam::ManagedSubagentControlService::WaitingFor(fixture.app, *std::ranges::find(fixture.app.agent_runs, run_id, &AgentRun::id)); };

	uam::AcpSessionState& child = uam::acp_detail::EnsureAcpSessionForChat(fixture.app, chat(child_id));
	child.running = true;
	UAM_ASSERT(uam::ManagedSubagentControlService::WaitingRequests(fixture.app).empty());
	UAM_ASSERT(status().empty());

	child.waiting_for_permission = true;
	child.pending_permission.request_id_json = "7";
	child.pending_permission.tool_call_id = "child-tool";
	child.pending_permission.title = "Run git status";
	const std::string forwarded = "subagent:" + child_id + ":7";
	// The root chat has no session of its own at first, then a stopped one, then a running one.
	for (int state = 0; state < 3; ++state)
	{
		if (state > 0) uam::acp_detail::EnsureAcpSessionForChat(fixture.app, chat("root")).running = state == 2;
		const nlohmann::json asked = summary("root");
		UAM_ASSERT_EQ(asked.at("pendingPermission").at("requestId"), nlohmann::json(forwarded));
		UAM_ASSERT_EQ(asked.at("pendingPermission").at("title"), nlohmann::json("Sub-agent Review the sidebar diff. is asking: Run git status"));
		UAM_ASSERT_EQ(asked.at("pendingPermission").at("toolCallId"), nlohmann::json(""));
		UAM_ASSERT(!asked.at("attentionKind").get<std::string>().empty());
		UAM_ASSERT(summary("other-root").value("pendingPermission", nlohmann::json()).is_null());
	}
	UAM_ASSERT(status() == "approval");

	std::string owner = "root", request = forwarded;
	UAM_ASSERT(uam::ManagedSubagentControlService::ResolveRequestOwner(fixture.app, owner, request));
	UAM_ASSERT_EQ(owner, child_id);
	UAM_ASSERT_EQ(request, std::string("7"));
	owner = "other-root";
	request = forwarded;
	UAM_ASSERT(!uam::ManagedSubagentControlService::ResolveRequestOwner(fixture.app, owner, request));
	owner = "root";
	request = "7";
	UAM_ASSERT(uam::ManagedSubagentControlService::ResolveRequestOwner(fixture.app, owner, request));
	UAM_ASSERT_EQ(owner, std::string("root"));

	// The chat's own request keeps its place; the sub-agent's returns once that is answered.
	uam::AcpSessionState& root = *uam::FindAcpSessionForChat(fixture.app, "root");
	root.waiting_for_permission = true;
	root.pending_permission.request_id_json = "1";
	UAM_ASSERT_EQ(summary("root").at("pendingPermission").at("requestId"), nlohmann::json("1"));
	root.pending_permission = {};
	root.waiting_for_permission = false;

	child.pending_permission = {};
	child.waiting_for_permission = false;
	child.waiting_for_user_input = true;
	child.pending_user_input.request_id_json = "8";
	child.pending_user_input.questions.push_back({});
	child.pending_user_input.questions.back().id = "branch";
	child.pending_user_input.questions.back().header = "Branch";
	child.pending_user_input.questions.back().question = "Which branch?";
	const nlohmann::json question = summary("root");
	UAM_ASSERT(question.at("pendingPermission").is_null());
	UAM_ASSERT_EQ(question.at("pendingUserInput").at("requestId"), nlohmann::json("subagent:" + child_id + ":8"));
	UAM_ASSERT_EQ(question.at("pendingUserInput").at("questions").at(0).at("header"), nlohmann::json("Sub-agent Review the sidebar diff. is asking: Branch"));
	UAM_ASSERT(status() == "answer");

	child.running = false;
	UAM_ASSERT(summary("root").at("pendingUserInput").is_null());
}

UAM_TEST(ManagedSubagentComputerUseIsAnsweredOnlyOnTheComputer)
{
	ManagedControlFixture fixture;
	const std::string child_id = "transcript-" + fixture.Add("root", {}, "running");
	uam::AcpSessionState& child = uam::acp_detail::EnsureAcpSessionForChat(fixture.app, *std::ranges::find(fixture.app.chats, child_id, &ChatSession::id));
	child.running = true;
	child.pending_permission.request_id_json = "7";
	const auto refused = [&](const char* action, const std::string& chat_id, const std::string& request, nlohmann::json answers = nlohmann::json::object())
	{ return uam::ManagedSubagentControlService::AnswersComputerUse(fixture.app, action, {{"chatId", chat_id}, {"requestId", request}, {"answers", std::move(answers)}}); };
	const std::string forwarded = "subagent:" + child_id + ":";
	UAM_ASSERT(!refused("resolveAcpPermission", "root", forwarded + "7"));
	child.pending_permission.desktop_only = true;
	UAM_ASSERT(refused("resolveAcpPermission", "root", forwarded + "7"));
	UAM_ASSERT(refused("resolveAcpPermission", child_id, "7"));
	UAM_ASSERT(!refused("cancelAcpTurn", "root", forwarded + "7"));
	UAM_ASSERT(refused("resolveAcpUserInput", "root", forwarded + "uam-control:cap:req", {{"computerUse", {"Allow"}}}));
	UAM_ASSERT(refused("resolveAcpUserInput", "root", forwarded + "uam-control:app-access:17"));
	UAM_ASSERT(refused("resolveAcpUserInput", "root", "uam-control:app-access:17"));
	UAM_ASSERT(!refused("resolveAcpUserInput", "root", forwarded + "uam-control:cap:req", {{"userQuestion", {"Yes"}}}));
}
