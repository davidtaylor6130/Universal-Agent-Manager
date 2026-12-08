#include "test_harness.h"
#include "common/paths/workspace_root.h"
#include "common/memory/memory_policy.h"

using namespace uam_test;

UAM_TEST(MemoryWorkerCompletionRetainsWorkspaceOwnershipAcrossMovesAndWorktreeChanges)
{
	for (const bool has_entry : {false, true})
	for (const std::string change : {"move", "directory", "worktree", "unchanged"})
	{
		TempDir temp("uam-memory-workspace-owner");
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.settings.memory_idle_delay_seconds = -1;
		app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
		app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
		const fs::path old_workspace = temp.root / "old-workspace";
		const fs::path new_workspace = temp.root / "new-workspace";
		fs::create_directories(old_workspace);
		fs::create_directories(new_workspace);
		app.folders = {{"old", "Old", old_workspace.string(), false}, {"new", "New", new_workspace.string(), false}};
		ChatSession chat;
		chat.id = "workspace-memory";
		chat.provider_id = "codex-cli";
		chat.folder_id = "old";
		chat.workspace_directory = old_workspace.string();
		chat.memory_enabled = true;
		chat.memory_level = "open";
		chat.messages.push_back({MessageRole::User, "Remember our project coding preference.", "now"});
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		app.chats.push_back(chat);
		uam::AsyncMemoryExtractionTask task;
		task.data_root = app.data_root;
		task.running = true;
		task.chat_id = chat.id;
		task.memory_level = uam::memory_policy::Resolve(app.settings, app.chats.front());
		task.message_count = 1;
		task.workspace_root = uam::paths::ResolveControllerWorkspaceRootPath(app, chat);
		task.state = std::make_shared<AsyncProcessTaskState>();
		task.state->result.ok = true;
		task.state->result.output = has_entry
		    ? R"({"memories":[{"scope":"local","category":"Lessons/User_Lessons","title":"Brace preference","memory":"Prefer Allman brace style in this project.","evidence":"User said: Please remember that this project uses Allman braces.","confidence":"high"}]})"
		    : R"({"memories":[]})";
		app.memory_extraction_tasks.push_back(std::move(task));
		if (change == "move")
		{
			UAM_ASSERT(ChatHistorySyncService().MoveChatToFolder(app, app.chats.front(), "new"));
			UAM_ASSERT_EQ(app.chats.front().workspace_directory, new_workspace.string());
		}
		else if (change == "directory") app.chats.front().workspace_directory = new_workspace.string();
		else if (change == "worktree")
		{
			app.chats.front().workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
			app.chats.front().workspace_worktree_directory = new_workspace.string();
		}
		MemoryService::SetWorkerBackoffForTests(app, app.chats.front(), uam::GetAppTimeSeconds() + 3600.0);
		app.memory_extraction_tasks.front().state->completed.store(true);
		UAM_ASSERT(MemoryService::ProcessDueMemoryWork(app));
		UAM_ASSERT(app.memory_extraction_tasks.empty());
		UAM_ASSERT_EQ(app.memory_extraction_queue.size(), change == "unchanged" ? std::size_t{0} : std::size_t{1});
		if (change != "unchanged") UAM_ASSERT_EQ(app.memory_extraction_queue.front().chat_id, chat.id);
		UAM_ASSERT_EQ(app.chats.front().memory_last_processed_message_count, change == "unchanged" ? 1 : 0);
		UAM_ASSERT_EQ(fs::exists(MemoryService::LocalMemoryRoot(old_workspace)), change == "unchanged" && has_entry);
		UAM_ASSERT(!fs::exists(MemoryService::LocalMemoryRoot(new_workspace)));
		// The activity refresh reads this workspace's memory files on a detached worker (#1213).
		MemoryService::WaitForActivityRefreshForTests(app);
	}
}

UAM_TEST(MemoryWorkerFailureBacksOffOnlyThatHostAndProvider)
{
	TempDir temp("uam-memory-host-backoff");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.memory_idle_delay_seconds = 0;
	app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
	ExecutionHost dead;
	dead.id = "dead"; dead.ssh_alias = "dead"; dead.transport = "ssh"; dead.platform = "linux"; dead.runner_status = "ready";
	app.settings.execution_hosts = {uam::execution_hosts::LocalHost(), dead};
	const fs::path workspace = temp.root / "workspace";
	fs::create_directories(workspace);
	const auto chat_on = [&](const std::string& id, const std::string& host)
	{
		ChatSession chat;
		chat.id = id;
		chat.provider_id = "codex-cli";
		chat.execution_host_id = host;
		chat.workspace_directory = workspace.string();
		chat.memory_enabled = true;
		chat.memory_level = "balanced";
		chat.messages_loaded = true;
		chat.messages.push_back({MessageRole::User, "Please remember that this project always uses Allman braces for every file.", "now"});
		app.chats.push_back(chat);
	};
	chat_on("remote-failed", "dead");
	chat_on("remote-other", "dead");
	chat_on("local", "local");
	uam::AsyncMemoryExtractionTask task;
	task.data_root = app.data_root;
	task.chat_id = "remote-failed";
	task.owner_provider_id = "codex-cli";
	task.memory_level = "balanced";
	task.remote_host = dead;
	task.remote_workspace = workspace.string();
	task.message_count = 1;
	task.state = std::make_shared<AsyncProcessTaskState>();
	task.state->provider_id = "codex-cli";
	task.state->result.error = "The remote runner bridge closed.";
	task.state->completed.store(true);
	task.extraction_state = std::make_shared<uam::AsyncMemoryExtractionState>();
	app.memory_extraction_tasks.push_back(std::move(task));
	UAM_ASSERT(MemoryService::ProcessDueMemoryWork(app));
	// The first tick records the failure and starts idle timers; the second queues chats whose idle delay (0 s) has passed.
	(void)MemoryService::ProcessDueMemoryWork(app);
	const auto queued = [&](const std::string& id) { return std::ranges::any_of(app.memory_extraction_queue, [&](const uam::QueuedMemoryExtractionTask& item) { return item.chat_id == id; }); };
	UAM_ASSERT(queued("local"));
	UAM_ASSERT(!queued("remote-other"));
	UAM_ASSERT(!queued("remote-failed"));
}

UAM_TEST(ColdMemoryPreparationCannotMarkANewWorkspaceProcessedFromAnOldLowSignalSnapshot)
{
	TempDir temp("uam-memory-cold-workspace-owner");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.memory_idle_delay_seconds = -1;
	const fs::path old_workspace = temp.root / "old";
	const fs::path new_workspace = temp.root / "new";
	fs::create_directories(old_workspace);
	fs::create_directories(new_workspace);
	app.folders = {{"old", "Old", old_workspace.string(), false}, {"new", "New", new_workspace.string(), false}};
	ChatSession chat;
	chat.id = "cold-workspace-memory";
	chat.provider_id = "codex-cli";
	chat.folder_id = "old";
	chat.workspace_directory = old_workspace.string();
	chat.memory_enabled = true;
	chat.messages.push_back({MessageRole::User, "Hello", "now"});
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	app.chats = ChatRepository::LoadLocalChatSummaries(app.data_root);
	UAM_ASSERT(!app.chats.front().messages_loaded);
	uam::AsyncMemoryExtractionTask task;
	task.data_root = app.data_root;
	task.running = true;
	task.chat_id = chat.id;
	task.memory_level = uam::memory_policy::Resolve(app.settings, app.chats.front());
	task.prepared_from_cold = true;
	task.source_persisted_message_count = app.chats.front().persisted_message_count;
	task.source_persisted_messages_digest = app.chats.front().persisted_messages_digest;
	task.workspace_root = uam::paths::ResolveControllerWorkspaceRootPath(app, app.chats.front());
	task.state = std::make_shared<AsyncProcessTaskState>();
	task.extraction_state = std::make_shared<uam::AsyncMemoryExtractionState>();
	task.extraction_state->hydrated_message_count = 1;
	task.extraction_state->hydrated_messages_digest = task.source_persisted_messages_digest;
	task.extraction_state->low_signal_skip = true;
	app.memory_extraction_tasks.push_back(std::move(task));
	UAM_ASSERT(ChatHistorySyncService().MoveChatToFolder(app, app.chats.front(), "new"));
	app.memory_extraction_tasks.front().state->completed.store(true);
	UAM_ASSERT(MemoryService::ProcessDueMemoryWork(app));
	UAM_ASSERT_EQ(app.chats.front().memory_last_processed_message_count, 0);
	UAM_ASSERT(!fs::exists(MemoryService::LocalMemoryRoot(old_workspace)));
	UAM_ASSERT(!fs::exists(MemoryService::LocalMemoryRoot(new_workspace)));
	MemoryService::StopMemoryTasks(app);
	for (const bool connection_changed : {false, true})
	{
		TempDir remote_temp("uam-memory-cold-host-owner");
		uam::AppState remote_app;
		remote_app.data_root = remote_temp.root / "data";
		remote_app.settings.memory_idle_delay_seconds = -1;
		ExecutionHost host;
		host.id = "remote";
		host.transport = "ssh";
		host.platform = "linux";
		host.ssh_alias = "fixture-host";
		remote_app.settings.execution_hosts.push_back(host);
		ChatSession remote_chat;
		remote_chat.id = "cold-remote-memory";
		remote_chat.provider_id = "codex-cli";
		remote_chat.execution_host_id = host.id;
		remote_chat.workspace_directory = "/srv/fixture";
		remote_chat.memory_enabled = true;
		remote_chat.messages.push_back({MessageRole::User, "Hello", "now"});
		UAM_ASSERT(ChatRepository::SaveChat(remote_app.data_root, remote_chat));
		remote_app.chats = ChatRepository::LoadLocalChatSummaries(remote_app.data_root);
		uam::AsyncMemoryExtractionTask remote_task;
		remote_task.data_root = remote_app.data_root;
		remote_task.running = true;
		remote_task.chat_id = remote_chat.id;
		remote_task.owner_provider_id = remote_chat.provider_id;
		remote_task.memory_level = "strict";
		remote_task.prepared_from_cold = true;
		remote_task.source_persisted_message_count = remote_app.chats.front().persisted_message_count;
		remote_task.source_persisted_messages_digest = remote_app.chats.front().persisted_messages_digest;
		remote_task.remote_host = host;
		remote_task.remote_workspace = remote_chat.workspace_directory;
		remote_task.state = std::make_shared<AsyncProcessTaskState>();
		remote_task.extraction_state = std::make_shared<uam::AsyncMemoryExtractionState>();
		remote_task.extraction_state->hydrated_message_count = 1;
		remote_task.extraction_state->hydrated_messages_digest = remote_task.source_persisted_messages_digest;
		remote_task.extraction_state->low_signal_skip = true;
		remote_task.state->completed.store(true);
		remote_app.memory_extraction_tasks.push_back(std::move(remote_task));
		if (connection_changed) remote_app.settings.execution_hosts.front().runner_directory = "changed-runner";
		UAM_ASSERT(MemoryService::ProcessDueMemoryWork(remote_app));
		UAM_ASSERT_EQ(remote_app.chats.front().memory_last_processed_message_count, connection_changed ? 0 : 1);
		MemoryService::StopMemoryTasks(remote_app);
	}

}

UAM_TEST(MemoryWorkerOutputWaitsForAStartingProviderTurn)
{
	// #883: a scan that finishes while the chat's turn has not started its provider process publishes nothing and
	// writes no progress, because the launch owns the saved queue record that carries memory progress.
	for (const std::string after : {"running", "ended"})
	{
		TempDir temp("uam-memory-starting-turn");
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.settings.memory_idle_delay_seconds = -1;
		app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
		app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
		const fs::path workspace = temp.root / "workspace";
		fs::create_directories(workspace);
		ChatSession chat;
		chat.id = "starting-memory";
		chat.provider_id = "codex-cli";
		chat.workspace_directory = workspace.string();
		chat.memory_enabled = true;
		chat.memory_level = "open";
		chat.messages.push_back({MessageRole::User, "Remember our project coding preference.", "now"});
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		app.chats.push_back(chat);
		app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
		uam::AcpSessionState& session = *app.acp_sessions.back();
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.processing = true; // The turn has begun; its provider process has not started.
		const auto complete_manual_scan = [&]
		{
			uam::AsyncMemoryExtractionTask task;
			task.data_root = app.data_root;
			task.running = true;
			task.chat_id = chat.id;
			task.scan_start_message_index = 0;
			task.memory_level = uam::memory_policy::Resolve(app.settings, app.chats.front());
			task.message_count = 1;
			task.workspace_root = uam::paths::ResolveControllerWorkspaceRootPath(app, app.chats.front());
			task.state = std::make_shared<AsyncProcessTaskState>();
			task.state->result.ok = true;
			task.state->result.output = R"({"memories":[{"scope":"local","category":"Lessons/User_Lessons","title":"Brace preference","memory":"Prefer Allman brace style in this project.","evidence":"User said: Please remember that this project uses Allman braces.","confidence":"high"}]})";
			task.state->completed.store(true);
			app.memory_extraction_tasks.push_back(std::move(task));
			// Keeps the requeued scan from starting a real worker in the same pass.
			MemoryService::SetWorkerBackoffForTests(app, app.chats.front(), uam::GetAppTimeSeconds() + 3600.0);
			UAM_ASSERT(MemoryService::ProcessDueMemoryWork(app));
			UAM_ASSERT(app.memory_extraction_tasks.empty());
		};
		// Prepared entries wait as temporary files; only a published entry is a .md file.
		const auto published_entries = [&]
		{
			std::size_t count = 0;
			const fs::path root = MemoryService::LocalMemoryRoot(workspace);
			if (fs::exists(root))
				for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root))
					count += entry.is_regular_file() && entry.path().extension() == ".md";
			return count;
		};
		const auto saved_progress = [&]
		{
			const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
			UAM_ASSERT(saved.has_value());
			return saved->memory_last_processed_message_count;
		};

		complete_manual_scan();
		UAM_ASSERT_EQ(published_entries(), std::size_t{0});
		UAM_ASSERT_EQ(app.chats.front().memory_last_processed_message_count, 0);
		UAM_ASSERT_EQ(saved_progress(), 0);
		UAM_ASSERT_EQ(app.memory_extraction_queue.size(), std::size_t{1});
		UAM_ASSERT_EQ(app.memory_extraction_queue.front().chat_id, chat.id);
		UAM_ASSERT(app.memory_extraction_queue.front().manual);

		// The requeued scan applies its output once the provider is running or the turn is over.
		app.memory_extraction_queue.clear();
		if (after == "running") session.running = true;
		else session.processing = false;
		complete_manual_scan();
		UAM_ASSERT_EQ(published_entries(), std::size_t{1});
		UAM_ASSERT_EQ(app.chats.front().memory_last_processed_message_count, 1);
		UAM_ASSERT_EQ(saved_progress(), 1);
		UAM_ASSERT(app.memory_extraction_queue.empty());
	}
}
