#include "test_harness.h"
#include "app/chat_lifecycle_service.h"
#include "cef/cef_push.h"

using namespace uam_test;

UAM_TEST(DeletionNativeCleanupFailurePreservesRecoveryEvidence)
{
	TempDir temp("uam-deletion-native-failure");
	ScopedEnvVar provider_home("GEMINI_CLI_HOME", (temp.root / "provider-home").string());
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat;
	chat.id = "victim";
	chat.branch_root_chat_id = chat.id;
	chat.provider_id = uam::provider_ids::kGeminiCli;
	chat.native_session_id = "native-victim";
	chat.workspace_directory = (temp.root / "workspace").string();
	fs::create_directories(chat.workspace_directory);
	app.chats = {chat};
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	const fs::path provider_root = temp.root / "provider-home" / ".gemini";
	fs::create_directories(provider_root / "tmp" / "private-project");
	UAM_ASSERT(uam::io::WriteTextFile(provider_root / "projects.json",
	    nlohmann::json{{"projects", {{chat.workspace_directory, "private-project"}}}}.dump()));
	const fs::path native_directory = ChatHistorySyncService().ResolveNativeHistoryChatsDirForChat(app, chat);
	UAM_ASSERT(!native_directory.empty());
	UAM_ASSERT(fs::equivalent(native_directory, provider_root / "tmp" / "private-project" / "chats"));
	const fs::path collision = native_directory / "native-victim.json";
	fs::create_directories(collision);
	UAM_ASSERT(uam::io::WriteTextFile(collision / "keep.txt", "private failure fixture"));
	uam::WorkspaceDeletionTask task;
	UAM_ASSERT(uam::PrepareChatDeletion(app, {chat.id}, task));
	UAM_ASSERT(uam::StageWorkspaceDeletion(task));
	uam::CommitWorkspaceDeletion(app, task);
	UAM_ASSERT(task.metadata_saved && !task.commit_rejected);
	UAM_ASSERT(!uam::CleanupWorkspaceDeletion(task));
	UAM_ASSERT(task.failure_detail.find("provider history could not be removed") != std::string::npos);
	UAM_ASSERT(fs::exists(app.data_root / "deletion-transaction.json"));
	UAM_ASSERT(fs::exists(app.data_root / ".deletion-transaction"));
	UAM_ASSERT_EQ(ReadFile(collision / "keep.txt"), "private failure fixture");
}

UAM_TEST(DeletionProgressCountsOwnedChatsAndWorkspacesAfterCleanup)
{
	TempDir temp("uam-deletion-progress");
	ScopedEnvVar provider_home("GEMINI_CLI_HOME", (temp.root / "provider-home").string());
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const std::string workspace = (temp.root / "workspace").string();
	fs::create_directories(workspace);
	app.folders = {{"delete", "Delete", workspace, false}, {"keep", "Keep", workspace, false}};
	UAM_ASSERT(ChatFolderStore::Save(app.data_root, app.folders));
	for (const std::string id : {"first", "second", "survivor"})
	{
		ChatSession chat;
		chat.id = id;
		chat.title = id;
		chat.branch_root_chat_id = id;
		chat.folder_id = id == "survivor" ? "keep" : "delete";
		chat.provider_id = uam::provider_ids::kCodexCli;
		chat.workspace_directory = workspace;
		app.chats.push_back(chat);
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	}
	const fs::path survivor_path = AppPaths::UamChatFilePath(app.data_root, "survivor");
	const std::string survivor_bytes = ReadFile(survivor_path);
	uam::WorkspaceDeletionTask task;
	UAM_ASSERT(uam::PrepareWorkspaceDeletion(app, {"delete", "delete"}, task));
	std::size_t last_completed = 0;
	task.progress = [&](std::size_t completed, std::size_t total, const std::string& label)
	{
		UAM_ASSERT_EQ(total, std::size_t(3));
		UAM_ASSERT_EQ(completed, last_completed + 1);
		UAM_ASSERT(!label.empty());
		UAM_ASSERT(!fs::exists(AppPaths::UamChatFilePath(app.data_root, "first")));
		UAM_ASSERT(!fs::exists(AppPaths::UamChatFilePath(app.data_root, "second")));
		UAM_ASSERT_EQ(ReadFile(survivor_path), survivor_bytes);
		last_completed = completed;
	};
	UAM_ASSERT(uam::StageWorkspaceDeletion(task));
	UAM_ASSERT_EQ(last_completed, std::size_t(0));
	uam::CommitWorkspaceDeletion(app, task);
	UAM_ASSERT_EQ(last_completed, std::size_t(0));
	UAM_ASSERT(uam::CleanupWorkspaceDeletion(task));
	UAM_ASSERT_EQ(last_completed, std::size_t(3));
	UAM_ASSERT(fs::exists(workspace));
	UAM_ASSERT(!fs::exists(app.data_root / "deletion-transaction.json"));
}

UAM_TEST(DeletionProgressReachesTheOpenPageWithStatePatchesAndClears)
{
	static std::string patch;
	uam::SetStatePatchObserverForTests([](const std::string& message) { patch = message; });
	struct Restore { ~Restore() { uam::SetStatePatchObserverForTests(nullptr); } } restore;
	uam::AppState app;
	uam::PushStateUpdate(nullptr, app);
	app.deletion_progress = uam::DeletionProgress{1, 3, "alpha"};
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	const nlohmann::json shown = nlohmann::json::parse(patch).at("data").at("deletionProgress");
	UAM_ASSERT_EQ(shown.at("completed").get<int>(), 1);
	UAM_ASSERT_EQ(shown.at("total").get<int>(), 3);
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	app.deletion_progress.reset();
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT(nlohmann::json::parse(patch).at("data").at("deletionProgress").is_null());
}

UAM_TEST(DeletionProgressDoesNotCountFailedStorageCleanup)
{
	TempDir temp("uam-deletion-progress-storage-failure");
	ScopedEnvVar provider_home("GEMINI_CLI_HOME", (temp.root / "provider-home").string());
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat;
	chat.id = "victim";
	chat.branch_root_chat_id = chat.id;
	chat.provider_id = uam::provider_ids::kCodexCli;
	chat.workspace_directory = (temp.root / "workspace").string();
	fs::create_directories(chat.workspace_directory);
	app.chats = {chat};
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	uam::WorkspaceDeletionTask task;
	UAM_ASSERT(uam::PrepareChatDeletion(app, {chat.id}, task));
	UAM_ASSERT(uam::StageWorkspaceDeletion(task));
	uam::CommitWorkspaceDeletion(app, task);
	UAM_ASSERT(task.metadata_saved);
	const fs::path collision = AppPaths::UamChatSummaryFilePath(app.data_root, chat.id);
	fs::remove(collision);
	fs::create_directories(collision);
	UAM_ASSERT(uam::io::WriteTextFile(collision / "keep.txt", "private storage failure"));
	std::size_t updates = 0;
	task.progress = [&](std::size_t, std::size_t, const std::string&) { ++updates; };
	UAM_ASSERT(!uam::CleanupWorkspaceDeletion(task));
	UAM_ASSERT_EQ(updates, std::size_t(0));
	UAM_ASSERT(fs::exists(app.data_root / "deletion-transaction.json"));
	UAM_ASSERT_EQ(ReadFile(collision / "keep.txt"), "private storage failure");
}

namespace
{
	ChatSession BatchDeletionChat(uam::AppState& app, const std::string& id, const std::string& root, const std::string& folder_id, const std::string& workspace)
	{
		ChatSession chat;
		chat.id = id;
		chat.title = "Title " + id;
		chat.branch_root_chat_id = root;
		chat.parent_chat_id = id == root ? "" : root;
		chat.folder_id = folder_id;
		chat.provider_id = uam::provider_ids::kCodexCli;
		chat.workspace_directory = workspace;
		app.chats.push_back(chat);
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		return chat;
	}

	std::vector<std::string> RemainingChatIds(const uam::AppState& app)
	{
		std::vector<std::string> ids;
		for (const ChatSession& chat : app.chats) ids.push_back(chat.id);
		std::ranges::sort(ids);
		return ids;
	}
}

UAM_TEST(DeletionRemovesChatsThatAreTooLargeOrDamagedToOpen)
{
	struct ReadLimit
	{
		~ReadLimit() { ChatRepository::SetMaxChatReadBytesForTests(0); }
	} restore_limit;
	for (const std::string kind : {"oversized", "damaged", "missing"})
		for (const bool restart : {false, true})
		{
			TempDir temp("uam-delete-unopenable-" + kind);
			ScopedEnvVar provider_home("GEMINI_CLI_HOME", (temp.root / "provider-home").string());
			ChatRepository::SetMaxChatReadBytesForTests(0);
			uam::AppState app;
			app.data_root = temp.root / "data";
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
			const std::string workspace = (temp.root / "workspace").string();
			fs::create_directories(workspace);
			ChatSession victim = BatchDeletionChat(app, "victim", "victim", "", workspace);
			victim.native_session_id = "019c3c97-3c20-75d1-be43-2a6e4e67b02d";
			victim.messages.push_back(Message{MessageRole::User, std::string(256 * 1024, 'x')});
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, victim));
			(void)BatchDeletionChat(app, "kept", "kept", "", workspace);
			app.chats = ChatRepository::LoadLocalChatSummaries(app.data_root);
			const fs::path primary = AppPaths::UamChatFilePath(app.data_root, victim.id);
			if (kind == "oversized") ChatRepository::SetMaxChatReadBytesForTests(64 * 1024);
			else
			{
				fs::remove(uam::io::MakeBackupPath(primary));
				if (kind == "damaged") UAM_ASSERT(uam::io::WriteTextFile(primary, "{ damaged"));
				else fs::remove(primary);
			}
			const std::string saved = kind == "missing" ? std::string() : ReadFile(primary);

			uam::WorkspaceDeletionTask task;
			UAM_ASSERT(uam::PrepareChatDeletion(app, {victim.id}, task));
			UAM_ASSERT(uam::StageWorkspaceDeletion(task));
			const fs::path staging = app.data_root / ".deletion-transaction";
			// A readable file of any size is its own recovery copy; a damaged one is kept beside a record without messages.
			const fs::path kept_copy = kind == "oversized" ? AppPaths::UamChatFilePath(staging, victim.id) : staging / "originals" / primary.filename();
			if (kind != "missing") UAM_ASSERT_EQ(ReadFile(kept_copy), saved);
			if (restart)
			{
				// UAM stopped right after staging: the next start finishes the deletion and still knows the provider session.
				const std::vector<ChatSession> pending = uam::ReadPendingDeletionChats(app.data_root);
				UAM_ASSERT_EQ(pending.size(), std::size_t{1});
				UAM_ASSERT_EQ(pending.front().native_session_id, std::string("019c3c97-3c20-75d1-be43-2a6e4e67b02d"));
				uam::AppState reopened;
				reopened.data_root = app.data_root;
				reopened.provider_profiles = app.provider_profiles;
				UAM_ASSERT(uam::RecoverPendingDeletionTransaction(reopened));
			}
			else
			{
				uam::CommitWorkspaceDeletion(app, task);
				UAM_ASSERT(uam::CleanupWorkspaceDeletion(task));
				UAM_ASSERT_EQ(RemainingChatIds(app), (std::vector<std::string>{"kept"}));
			}
			UAM_ASSERT(!fs::exists(primary));
			UAM_ASSERT(!fs::exists(staging));
			UAM_ASSERT(!fs::exists(app.data_root / "deletion-transaction.json"));
			UAM_ASSERT(fs::exists(AppPaths::UamChatFilePath(app.data_root, "kept")));
		}
}

UAM_TEST(DeletionBatchDeletesEveryUnblockedFamilyAndReportsEachBlockedOne)
{
	TempDir temp("uam-deletion-batch-partial");
	ScopedEnvVar provider_home("GEMINI_CLI_HOME", (temp.root / "provider-home").string());
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const std::string workspace = (temp.root / "workspace").string();
	fs::create_directories(workspace);
	BatchDeletionChat(app, "first", "first", "", workspace);
	BatchDeletionChat(app, "first-branch", "first", "", workspace);
	BatchDeletionChat(app, "blocked", "blocked", "", workspace);
	BatchDeletionChat(app, "third", "third", "", workspace);
	BatchDeletionChat(app, "survivor", "survivor", "", workspace);
	app.pending_chat_save_at_by_chat_id["blocked"] = 1.0;

	app.status_line = "Ready.";
	uam::WorkspaceDeletionTask task;
	UAM_ASSERT(uam::PrepareChatDeletionBatch(app, {"first", "first-branch", "blocked", "third"}, task));
	UAM_ASSERT_EQ(app.status_line, std::string("Ready."));
	UAM_ASSERT(task.deleted_ids == std::unordered_set<std::string>({"first", "first-branch", "third"}));
	UAM_ASSERT_EQ(task.rejected.size(), std::size_t(1));
	UAM_ASSERT_EQ(task.rejected[0].id, std::string("blocked"));
	UAM_ASSERT_EQ(task.rejected[0].error, std::string("Wait for chat history to finish saving."));
	UAM_ASSERT(uam::StageWorkspaceDeletion(task));
	uam::CommitWorkspaceDeletion(app, task);
	UAM_ASSERT(!task.commit_rejected);
	UAM_ASSERT(uam::CleanupWorkspaceDeletion(task));
	UAM_ASSERT(RemainingChatIds(app) == std::vector<std::string>({"blocked", "survivor"}));
	UAM_ASSERT(fs::exists(AppPaths::UamChatFilePath(app.data_root, "blocked")));
	UAM_ASSERT(!fs::exists(AppPaths::UamChatFilePath(app.data_root, "third")));
}

UAM_TEST(DeletionBatchKeepsBranchFamilyWholeWhenOneBranchIsBlocked)
{
	TempDir temp("uam-deletion-batch-family");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const std::string workspace = (temp.root / "workspace").string();
	fs::create_directories(workspace);
	BatchDeletionChat(app, "first", "first", "", workspace);
	BatchDeletionChat(app, "first-branch", "first", "", workspace);
	BatchDeletionChat(app, "third", "third", "", workspace);
	app.pending_chat_save_at_by_chat_id["first-branch"] = 1.0;

	uam::WorkspaceDeletionTask task;
	UAM_ASSERT(uam::PrepareChatDeletionBatch(app, {"first-branch", "first", "third"}, task));
	UAM_ASSERT(task.deleted_ids == std::unordered_set<std::string>({"third"}));
	UAM_ASSERT_EQ(task.rejected.size(), std::size_t(1));
	UAM_ASSERT_EQ(task.rejected[0].id, std::string("first"));

	app.pending_chat_save_at_by_chat_id["third"] = 1.0;
	uam::WorkspaceDeletionTask refused;
	UAM_ASSERT(!uam::PrepareChatDeletionBatch(app, {"first", "first-branch", "third"}, refused));
	UAM_ASSERT(app.status_line.starts_with("None of the selected items could be deleted."));
	UAM_ASSERT(app.status_line.find("\"Title first\": Wait for chat history to finish saving.") != std::string::npos);
	UAM_ASSERT(app.status_line.find("\"Title third\": Wait for chat history to finish saving.") != std::string::npos);
	UAM_ASSERT(refused.deleted_ids.empty());
}

UAM_TEST(DeletionBatchDeletesUnblockedWorkspacesAndReportsBlockedOnes)
{
	TempDir temp("uam-deletion-batch-workspaces");
	ScopedEnvVar provider_home("GEMINI_CLI_HOME", (temp.root / "provider-home").string());
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const std::string workspace = (temp.root / "workspace").string();
	fs::create_directories(workspace);
	app.folders = {{"delete", "Delete", workspace, false}, {"blocked", "Blocked", workspace, false}};
	UAM_ASSERT(ChatFolderStore::Save(app.data_root, app.folders));
	BatchDeletionChat(app, "gone", "gone", "delete", workspace);
	BatchDeletionChat(app, "saving", "saving", "blocked", workspace);
	app.pending_chat_save_at_by_chat_id["saving"] = 1.0;

	uam::WorkspaceDeletionTask task;
	UAM_ASSERT(uam::PrepareWorkspaceDeletionBatch(app, {"delete", "blocked"}, task));
	UAM_ASSERT(task.folder_ids == std::vector<std::string>({"delete"}));
	UAM_ASSERT_EQ(task.rejected.size(), std::size_t(1));
	UAM_ASSERT_EQ(task.rejected[0].id, std::string("blocked"));
	UAM_ASSERT(uam::StageWorkspaceDeletion(task));
	uam::CommitWorkspaceDeletion(app, task);
	UAM_ASSERT(!task.commit_rejected);
	UAM_ASSERT(uam::CleanupWorkspaceDeletion(task));
	UAM_ASSERT(RemainingChatIds(app) == std::vector<std::string>({"saving"}));
	UAM_ASSERT_EQ(app.folders.size(), std::size_t(1));
	UAM_ASSERT_EQ(app.folders[0].id, std::string("blocked"));
}
