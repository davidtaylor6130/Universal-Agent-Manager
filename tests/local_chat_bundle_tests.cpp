#include "test_harness.h"
#include "app/local_chat_bundle_service.h"

using namespace uam_test;

namespace
{
	ChatSession ExportTemporaryTranscript(const fs::path& source, const fs::path& bundle)
	{
		ChatSession chat;
		chat.id = "portable-side-chat";
		chat.provider_id = "codex-cli";
		chat.title = "Keep this transcript";
		chat.temporary_parent_chat_id = "source-owner";
		chat.side_cleanup_requested = true;
		chat.provider_handoff_context = "Source-only instructions";
		chat.provider_handoff_session_id = "source-session";
		chat.provider_handoff_cli_contexts.push_back({"local", "/source/runtime-context/owned", "source-connection"});
		chat.messages.push_back(Message{MessageRole::User, "Portable history"});
		UAM_ASSERT(ChatRepository::SaveChat(source, chat));
		UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
		return chat;
	}
}

UAM_TEST(LocalChatBundleImportedSideTranscriptSurvivesStartupCleanup)
{
	TempDir temp("uam-bundle-side-startup");
	const fs::path source = temp.root / "source";
	const fs::path bundle = temp.root / "bundle";
	const fs::path target = temp.root / "target";
	const ChatSession original = ExportTemporaryTranscript(source, bundle);
	const std::string source_bytes = ReadFile(AppPaths::UamChatFilePath(source, original.id));
	UAM_ASSERT(uam::LocalChatBundleService::Import(target, bundle).ok);
	uam::AppState app;
	app.data_root = target;
	app.chats = ChatRepository::LoadLocalChatSummaries(target);
	// Exercise the actual startup cleanup path, without launching a provider.
	for (const ChatSession& chat : std::vector<ChatSession>(app.chats))
		if (!chat.temporary_parent_chat_id.empty())
			(void)uam::RequestTemporarySideChatCleanup(app, chat.id);
	UAM_ASSERT(!uam::PollTemporarySideChatCleanup(app));
	UAM_ASSERT_EQ(app.chats.size(), std::size_t{1});
	const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(target, original.id);
	UAM_ASSERT(persisted.has_value());
	UAM_ASSERT_EQ(persisted->messages, original.messages);
	UAM_ASSERT_EQ(ReadFile(AppPaths::UamChatFilePath(source, original.id)), source_bytes);
}

UAM_TEST(LocalChatBundleImportKeepsOnlyAbsoluteLocalWorkspaceLocations)
{
	TempDir temp("uam-bundle-workspace-location");
	const fs::path source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	const fs::path repo = temp.root / "repo";
	fs::create_directories(repo);
	ChatFolder folder;
	folder.id = "repo-folder";
	folder.directory = repo.string();
	UAM_ASSERT(ChatFolderStore::Save(target, {folder}));
	const auto save = [&](const std::string& id, const std::string& host, const std::string& directory)
	{
		ChatSession chat;
		chat.id = id;
		chat.provider_id = "codex-cli";
		chat.execution_host_id = host;
		chat.workspace_directory = directory;
		chat.messages.push_back(Message{MessageRole::User, "Portable history"});
		UAM_ASSERT(ChatRepository::SaveChat(source, chat));
	};
	save("absolute-local", "local", repo.string());
	// A remote path naming a registered local folder must not survive the rebind to "local".
	save("remote-host", "ssh-remote", repo.string());
	save("relative-local", "local", "relative/repo");
	save("home-local", "local", "~/repo");
	UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
	UAM_ASSERT(uam::LocalChatBundleService::Import(target, bundle).ok);

	const auto kept = ChatRepository::LoadLocalChat(target, "absolute-local");
	UAM_ASSERT(kept.has_value());
	UAM_ASSERT_EQ(kept->workspace_directory, repo.string());
	UAM_ASSERT_EQ(kept->folder_id, folder.id);
	for (const std::string id : {"remote-host", "relative-local", "home-local"})
	{
		const auto cleared = ChatRepository::LoadLocalChat(target, id);
		UAM_ASSERT(cleared.has_value());
		UAM_ASSERT(cleared->workspace_directory.empty());
		UAM_ASSERT(cleared->folder_id.empty());
		UAM_ASSERT_EQ(cleared->execution_host_id, std::string("local"));
		UAM_ASSERT(cleared->imported_read_only);
	}
}

UAM_TEST(LocalChatBundleImportNeverRetainsOrProbesNetworkWorkspaceLocations)
{
	// Allowlist, checked for both path shapes regardless of the host OS.
	const std::vector<std::string_view> rejected = {"", "\\??\\UNC\\x\\y", "\\??\\C:\\x", "\\\\?\\C:\\x", "\\\\.\\pipe\\x", "//x/y", "\\\\x\\y",
	    "C:x", "\\x", "file:///x", "/\\x", " C:\\repo", " /Users/a/repo", "relative/x", "~/repo"};
	for (const bool windows : {true, false})
		for (const std::string_view spelling : rejected)
			UAM_ASSERT(!uam::paths::IsPlainLocalAbsoluteWorkspacePath(spelling, windows));
	for (const std::string_view spelling : {"C:\\repo", "C:/repo", "z:\\repo"})
	{
		UAM_ASSERT(uam::paths::IsPlainLocalAbsoluteWorkspacePath(spelling, true));
		UAM_ASSERT(!uam::paths::IsPlainLocalAbsoluteWorkspacePath(spelling, false));
	}
	for (const std::string_view spelling : {"/Users/a/repo", "/"})
	{
		UAM_ASSERT(uam::paths::IsPlainLocalAbsoluteWorkspacePath(spelling, false));
		UAM_ASSERT(!uam::paths::IsPlainLocalAbsoluteWorkspacePath(spelling, true));
	}

	TempDir temp("uam-bundle-network-location");
	const fs::path source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	const std::vector<std::string> network = {"\\\\attacker\\share\\repo", "//attacker/share/repo", "\\\\?\\UNC\\attacker\\share\\repo", "\\\\.\\pipe\\repo",
	    "\\??\\UNC\\attacker\\share\\repo", "\\??\\C:\\repo", "\\\\?\\C:\\repo", "C:repo", "\\repo", "file:///repo"};
	for (std::size_t index = 0; index < network.size(); ++index)
	{
		ChatSession chat;
		chat.id = "network-" + std::to_string(index);
		chat.provider_id = "codex-cli";
		chat.workspace_directory = network[index];
		chat.messages.push_back(Message{MessageRole::User, "Portable history"});
		UAM_ASSERT(ChatRepository::SaveChat(source, chat));
	}
	UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
	UAM_ASSERT(uam::LocalChatBundleService::Import(target, bundle).ok);
	for (std::size_t index = 0; index < network.size(); ++index)
	{
		const auto imported = ChatRepository::LoadLocalChat(target, "network-" + std::to_string(index));
		UAM_ASSERT(imported.has_value());
		UAM_ASSERT(imported->workspace_directory.empty());
		UAM_ASSERT(imported->folder_id.empty());
	}

	// Shared folder recovery also refuses non-plain locations already saved on an imported copy,
	// even when a registered folder spells the same location.
	uam::AppState app;
	for (const std::string directory : {"//attacker/share/repo", "\\??\\UNC\\attacker\\share\\repo"})
	{
		ChatFolder folder;
		folder.id = "folder-" + std::to_string(app.folders.size());
		folder.directory = directory;
		app.folders.push_back(folder);
		ChatSession imported;
		imported.id = "saved-copy-" + std::to_string(app.chats.size());
		imported.imported_read_only = true;
		imported.workspace_directory = directory;
		app.chats.push_back(imported);
	}
	ChatDomainService().NormalizeChatFolderAssignments(app);
	for (const ChatSession& chat : app.chats) UAM_ASSERT(chat.folder_id.empty());
	const auto preview = uam::PreviewUnsortedWorkspaceFolders(app);
	UAM_ASSERT(preview.groups.empty() && preview.missing.empty());
	UAM_ASSERT_EQ(preview.unavailable.size(), app.chats.size());
	for (const auto& chat : preview.unavailable)
		UAM_ASSERT_EQ(chat.reason, std::string("Imported location is not a plain local path"));
}

UAM_TEST(ImportedRemoteHostChatsKeepHostPathFolderMatchingAndRecovery)
{
	// Native Copilot/agent-history imports are read-only but keep their SSH host; the local
	// bundle allowlist must not judge their host paths by this computer's path rules.
	uam::AppState app;
	ExecutionHost host;
	host.id = "windows-host";
	host.transport = "ssh";
	host.platform = "windows";
	app.settings.execution_hosts.push_back(host);
	ChatFolder folder;
	folder.id = "remote-folder";
	folder.execution_host_id = host.id;
	folder.directory = "C:\\Users\\a\\repo";
	app.folders.push_back(folder);
	const auto imported = [&](const std::string& id, const std::string& directory)
	{
		ChatSession chat;
		chat.id = id;
		chat.imported_read_only = true;
		chat.execution_host_id = host.id;
		chat.workspace_directory = directory;
		app.chats.push_back(chat);
	};
	imported("remote-matched", folder.directory);
	imported("remote-unsorted", "C:\\Users\\a\\other");
	ChatDomainService().NormalizeChatFolderAssignments(app);
	UAM_ASSERT_EQ(app.chats[0].folder_id, folder.id);
	UAM_ASSERT(app.chats[1].folder_id.empty());
	const auto preview = uam::PreviewUnsortedWorkspaceFolders(app);
	UAM_ASSERT(preview.unavailable.empty() && preview.missing.empty());
	UAM_ASSERT_EQ(preview.groups.size(), std::size_t{1});
	UAM_ASSERT_EQ(preview.groups.front().execution_host_id, host.id);
	UAM_ASSERT_EQ(preview.groups.front().chat_ids, std::vector<std::string>{"remote-unsorted"});
}

UAM_TEST(LocalChatBundleImportDropsSourceCleanupAndHandoffAuthority)
{
	TempDir temp("uam-bundle-source-authority");
	const fs::path target = temp.root / "target";
	const ChatSession original = ExportTemporaryTranscript(temp.root / "source", temp.root / "bundle");
	UAM_ASSERT(uam::LocalChatBundleService::Import(target, temp.root / "bundle").ok);
	const nlohmann::json persisted = nlohmann::json::parse(ReadFile(AppPaths::UamChatFilePath(target, original.id)));
	UAM_ASSERT_EQ(persisted.value("temporary_parent_chat_id", ""), std::string{});
	UAM_ASSERT(!persisted.value("side_cleanup_requested", false));
	UAM_ASSERT_EQ(persisted.value("provider_handoff_context", ""), std::string{});
	UAM_ASSERT_EQ(persisted.value("provider_handoff_session_id", ""), std::string{});
	UAM_ASSERT(persisted["provider_handoff_cli_contexts"].empty());
}

UAM_TEST(ChatRepositoryKeepsPreviouslyImportedSideTranscriptsPassive)
{
	TempDir temp("uam-bundle-legacy-passive");
	ChatSession legacy;
	legacy.id = "legacy-imported-side";
	legacy.imported_read_only = true;
	legacy.temporary_parent_chat_id = "old-owner";
	legacy.side_cleanup_requested = true;
	legacy.provider_handoff_context = "Old handoff";
	legacy.provider_handoff_session_id = "old-session";
	legacy.provider_handoff_cli_contexts.push_back({"local", "/old/context", "old-connection"});
	legacy.messages.push_back(Message{MessageRole::User, "Retain me"});
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, legacy));
	const std::string original_bytes = ReadFile(AppPaths::UamChatFilePath(temp.root, legacy.id));
	for (const bool include_messages : {false, true})
	{
		const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(temp.root, legacy.id, include_messages);
		UAM_ASSERT(loaded.has_value());
		UAM_ASSERT(loaded->temporary_parent_chat_id.empty());
		UAM_ASSERT(!loaded->side_cleanup_requested);
		UAM_ASSERT(loaded->provider_handoff_context.empty());
		UAM_ASSERT(loaded->provider_handoff_session_id.empty());
		UAM_ASSERT(loaded->provider_handoff_cli_contexts.empty());
		if (include_messages) UAM_ASSERT_EQ(loaded->messages, legacy.messages);
	}
	UAM_ASSERT_EQ(ReadFile(AppPaths::UamChatFilePath(temp.root, legacy.id)), original_bytes);
}

UAM_TEST(LocalChatBundleExportOmitsPrivateProviderCompanionAuthority)
{
	TempDir temp("uam-bundle-provider-authority");
	ChatSession chat;
	chat.id = "native-companion";
	chat.provider_id = "opencode-cli";
	chat.execution_host_id = "remote-host";
	chat.remote_process_exists = true;
	chat.remote_process_control_token = "private-runner-control-token";
	chat.remote_launch_agent_policy = uam::AcpRemoteLaunchAgentPolicy{
	    .process_control_token = chat.remote_process_control_token,
	    .agent_id = "private-agent",
	    .definition_snapshot = "Private launch definition",
	    .workspace_access = "read"};
	chat.remote_opencode_native_port = 41234;
	chat.remote_opencode_native_token = "private-native-companion-token";
	chat.messages.push_back(Message{MessageRole::User, "Retain the conversation"});
	const auto source = temp.root / "source";
	UAM_ASSERT(ChatRepository::SaveChat(source, chat));
	const auto before = ReadFile(AppPaths::UamChatFilePath(source, chat.id));
	UAM_ASSERT(uam::LocalChatBundleService::Export(source, temp.root / "bundle").ok);
	const auto exported = ReadFile(AppPaths::UamChatFilePath(temp.root / "bundle", chat.id));
	UAM_ASSERT(exported.find(chat.remote_process_control_token) == std::string::npos);
	UAM_ASSERT(exported.find("Private launch definition") == std::string::npos);
	UAM_ASSERT(!nlohmann::json::parse(exported).contains("remote_launch_agent_policy"));
	UAM_ASSERT(exported.find(chat.remote_opencode_native_token) == std::string::npos);
	UAM_ASSERT_EQ(ReadFile(AppPaths::UamChatFilePath(source, chat.id)), before);
	UAM_ASSERT(uam::LocalChatBundleService::Import(temp.root / "target", temp.root / "bundle").ok);
	const auto loaded = ChatRepository::LoadLocalChat(temp.root / "target", chat.id);
	UAM_ASSERT(loaded.has_value());
	UAM_ASSERT_EQ(loaded->messages, chat.messages);
	UAM_ASSERT(loaded->remote_opencode_native_token.empty() && loaded->remote_process_control_token.empty());
	UAM_ASSERT(!loaded->remote_launch_agent_policy);
	UAM_ASSERT(!loaded->remote_process_exists);
}

UAM_TEST(LocalChatBundleExportRedactsRawAuthorityAfterPassiveNormalization)
{
	TempDir temp("uam-bundle-stale-native-authority");
	for (const bool read_only : {false, true})
	for (const bool receipt_only : {false, true})
	{
		ChatSession chat;
		chat.id = std::string(read_only ? "passive-native-token" : "local-native-token") + (receipt_only ? "-receipt-only" : "");
		chat.imported_read_only = read_only;
		chat.messages.push_back(Message{MessageRole::Assistant, "Retained history"});
		const auto source = temp.root / "source";
		UAM_ASSERT(ChatRepository::SaveChat(source, chat));
		const auto file = AppPaths::UamChatFilePath(source, chat.id);
		auto raw = nlohmann::json::parse(ReadFile(file));
		raw["remote_opencode_native_token"] = receipt_only ? "" : "stale-private-native-token";
		raw["remote_opencode_native_port"] = 41234;
		raw["remote_process_control_token"] = receipt_only ? "" : "stale-private-runner-token";
		raw["remote_manual_compaction_boundary_json"] = nlohmann::json{{"kind", "claude_manual_compaction_terminal"}, {"processControlToken", "stale-private-maintenance-token"}}.dump();
		UAM_ASSERT(uam::io::WriteTextFile(file, raw.dump()));
		const auto loaded = ChatRepository::LoadLocalChat(source, chat.id);
		UAM_ASSERT(loaded.has_value() && loaded->remote_opencode_native_token.empty());
		// The first full chat-list load migrates a legacy OpenCode password out of the file; export then leaves it untouched.
		(void)ChatRepository::LoadLocalChatSummaries(source);
		if (!read_only) UAM_ASSERT(ReadFile(file).find("stale-private-native-token") == std::string::npos);
		const auto before = ReadFile(file);
		const auto bundle = temp.root / ("bundle-" + chat.id);
		UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
		const auto exported = ReadFile(AppPaths::UamChatFilePath(bundle, chat.id));
		UAM_ASSERT(exported.find("stale-private-native-token") == std::string::npos);
		UAM_ASSERT(exported.find("stale-private-runner-token") == std::string::npos);
		UAM_ASSERT(exported.find("stale-private-maintenance-token") == std::string::npos);
		UAM_ASSERT(nlohmann::json::parse(exported).value("remote_manual_compaction_boundary_json", "").empty());
		UAM_ASSERT_EQ(ReadFile(file), before);
	}
}

// Native originals are portable bytes, not merely owner-bound JSON references.
// Keep these public Export/Import contracts independent of bundle filenames/version.
#include "app/attachment_preview_service.h"
#include "common/chat/native_attachment_assets.h"
#include "common/chat/native_media_chat_save.h"

#if defined(__APPLE__) || defined(_WIN32)
namespace
{
	namespace bundle_assets = uam::native_assets;

	std::string BundlePngBytes()
	{
		std::string bytes;
		UAM_ASSERT(uam::base64::Decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg==", bytes));
		return bytes;
	}

	MessageAttachment BundlePendingOriginal(const std::string& bytes, const std::string& mime, const std::string& part)
	{
		MessageAttachment a;
		a.id = "attachment-" + part;
		a.name = "Original " + part;
		a.kind = mime == "image/png" ? "image" : "file";
		a.source = AttachmentSource::NativeInlinePending;
		a.origin_execution_host_id = "local";
		a.native_part_key = "v1:native-session/message/" + part;
		a.native_tool_call_id = "recorded-tool-" + part;
		a.native_source_field = "toolCalls/" + a.native_tool_call_id + "/result/0";
		std::string error;
		a.native_inline_payload = bundle_assets::MakeInlinePayload(uam::base64::Encode(bytes), mime,
		    std::make_shared<bundle_assets::PayloadBudget>(), error);
		UAM_ASSERT(a.native_inline_payload && error.empty());
		a.mime_type = a.native_inline_payload->MimeType();
		a.content_digest = a.native_inline_payload->Digest();
		a.size_bytes = a.native_inline_payload->DecodedSize();
		return a;
	}

	ChatSession SaveBundleNativeOriginals(const fs::path& root, bool destination_originals = false)
	{
		fs::create_directories(root);
		ChatSession chat;
		chat.id = "portable-native-originals";
		chat.title = destination_originals ? "Existing destination history" : "Portable native history";
		chat.provider_id = "gemini-cli";
		chat.native_session_id = "provider-session-is-not-the-UAM-owner";
		chat.execution_host_id = "local";
		chat.workspace_directory = root.string();
		chat.created_at = "2026-10-16T12:00:00Z";
		chat.updated_at = chat.created_at;
		chat.messages.push_back(Message{MessageRole::Assistant, "Retained tool originals"});
		UAM_ASSERT(ChatRepository::SaveChat(root, chat));
		chat.messages.front().attachments.push_back(BundlePendingOriginal(
		    destination_originals ? std::string("existing destination original") : BundlePngBytes(),
		    destination_originals ? "application/x-destination-original" : "image/png", "message-part"));
		chat.messages.front().attachments.push_back(BundlePendingOriginal(
		    destination_originals ? std::string("existing queued original") : std::string("\0Q\0R\xff", 5),
		    "application/x-opaque-original", "queue-only-part"));
		const auto revision = ChatRepository::ChatStorageRevision(root, chat.id);
		UAM_ASSERT(revision);
		std::string error;
		auto prepared = uam::PreparedNativeMediaChatSave::Prepare(root, chat, *revision, error);
		UAM_ASSERT(prepared && error.empty());
		UAM_ASSERT(prepared->Publish(error));
		UAM_ASSERT(prepared->PrimaryAcknowledged());
		UAM_ASSERT(prepared->AcknowledgeOriginals(error));
		auto committed = prepared->TakeCommittedChat();
		UAM_ASSERT(committed);
		chat = std::move(*committed);
		// Persistence supports already-owned queued originals. Pending input admission
		// and queue delivery algorithms are outside this bundle contract.
		uam::AcpQueuedUserPromptState prompt;
		prompt.id = "archived-queued-input";
		prompt.text = "Retain the queue-only original without dispatching it";
		prompt.attachments.push_back(chat.messages.front().attachments.back());
		chat.messages.front().attachments.pop_back();
		chat.acp_queued_prompts.push_back(std::move(prompt));
		UAM_ASSERT(ChatRepository::SaveChat(root, chat));
		const auto loaded = ChatRepository::LoadLocalChat(root, chat.id);
		UAM_ASSERT(loaded && loaded->acp_queued_prompts.size() == 1);
		UAM_ASSERT_EQ(loaded->acp_queued_prompts.front().attachments, chat.acp_queued_prompts.front().attachments);
		return *loaded;
	}

	std::map<fs::path, std::string> BundleFileSnapshot(const fs::path& root)
	{
		std::map<fs::path, std::string> files;
		if (fs::exists(root))
			for (const auto& entry : fs::recursive_directory_iterator(root))
				if (fs::is_regular_file(entry.symlink_status()))
					files.emplace(entry.path().lexically_relative(root), ReadFile(entry.path()));
		return files;
	}

	fs::path FindBundleOriginalFile(const fs::path& root, const std::string& bytes)
	{
		std::vector<fs::path> matches;
		for (const auto& entry : fs::recursive_directory_iterator(root))
			if (fs::is_regular_file(entry.symlink_status()) && entry.file_size() == bytes.size() && ReadFile(entry.path()) == bytes)
				matches.push_back(entry.path());
		// The transfer must carry an actual opaque original file; no layout/name is
		// prescribed, and this fixture never grants production path-copy authority.
		UAM_ASSERT_EQ(matches.size(), std::size_t{1});
		return uam_test::NativePath(matches.front());
	}

	void AssertBundleOriginal(const fs::path& root, const std::string& owner,
	    const MessageAttachment& expected, const MessageAttachment& actual, const std::string& bytes)
	{
		UAM_ASSERT_EQ(actual.source, AttachmentSource::OwnedNativeAsset);
		UAM_ASSERT(bundle_assets::IsKeyForOwner(owner, actual.native_asset_key));
		UAM_ASSERT(!actual.native_inline_payload);
		auto normalized = actual;
		normalized.native_asset_key = expected.native_asset_key;
		UAM_ASSERT_EQ(normalized, expected); // Includes MIME, digest and every native source association.
		const auto original = bundle_assets::ReadOwned(root, owner, actual.native_asset_key);
		UAM_ASSERT(original.ok && original.error.empty());
		UAM_ASSERT_EQ(original.bytes, bytes);
	}

	void AssertBundleNativeImport(const fs::path& source_root, const fs::path& target, const ChatSession& source, const std::string& imported_id)
	{
		const auto loaded = ChatRepository::LoadLocalChat(target, imported_id);
		UAM_ASSERT(loaded && loaded->messages.size() == 1 && loaded->messages.front().attachments.size() == 1);
		UAM_ASSERT(loaded->imported_read_only);
		UAM_ASSERT(loaded->native_session_id.empty() && loaded->workspace_directory == source.workspace_directory);
		UAM_ASSERT(!loaded->uam_control_enabled && loaded->agent_run_id.empty());
		UAM_ASSERT(loaded->acp_queued_prompts.empty() && loaded->acp_dispatched_queued_prompt_count == 0);
		const auto& expected = source.messages.front().attachments.front();
		const auto& actual = loaded->messages.front().attachments.front();
		AssertBundleOriginal(target, imported_id, expected, actual, BundlePngBytes());
		auto normalized_messages = loaded->messages;
		normalized_messages.front().attachments.front().native_asset_key = expected.native_asset_key;
		UAM_ASSERT_EQ(normalized_messages, source.messages);
		// Read the archival association from canonical storage, since passive loads
		// intentionally suppress runnable queued input rather than resuming it.
		const auto raw = nlohmann::json::parse(ReadFile(AppPaths::UamChatFilePath(target, imported_id)));
		UAM_ASSERT_EQ(raw.at("acp_queued_prompts").size(), std::size_t{1});
		const auto& queued = raw.at("acp_queued_prompts").at(0);
		UAM_ASSERT_EQ(queued.at("id").get<std::string>(), source.acp_queued_prompts.front().id);
		UAM_ASSERT_EQ(queued.at("text").get<std::string>(), source.acp_queued_prompts.front().text);
		UAM_ASSERT_EQ(queued.at("attachments").size(), std::size_t{1});
		const auto& archived = queued.at("attachments").at(0);
		const auto& queue_expected = source.acp_queued_prompts.front().attachments.front();
		auto archive_expected = nlohmann::json::parse(ReadFile(AppPaths::UamChatFilePath(source_root, source.id)))
		    .at("acp_queued_prompts").at(0).at("attachments").at(0);
		archive_expected["nativeAssetKey"] = archived.at("nativeAssetKey");
		UAM_ASSERT_EQ(archived, archive_expected);
		auto queue_actual = queue_expected;
		queue_actual.native_asset_key = archived.at("nativeAssetKey").get<std::string>();
		AssertBundleOriginal(target, imported_id, queue_expected, queue_actual, std::string("\0Q\0R\xff", 5));
		if (imported_id != source.id)
		{
			UAM_ASSERT(!bundle_assets::IsKeyForOwner(source.id, actual.native_asset_key));
			UAM_ASSERT(!bundle_assets::IsKeyForOwner(source.id, queue_actual.native_asset_key));
			UAM_ASSERT(!bundle_assets::ReadOwned(target, source.id, actual.native_asset_key).ok);
			UAM_ASSERT(!bundle_assets::ReadOwned(target, source.id, queue_actual.native_asset_key).ok);
		}
	}
}

UAM_TEST(LocalChatBundleNativeOriginalsRoundTripIntoFreshRoot)
{
	TempDir temp("uam-bundle-native-original-roundtrip");
	const auto source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	const auto chat = SaveBundleNativeOriginals(source);
	const auto before = BundleFileSnapshot(source);
	const auto exported = uam::LocalChatBundleService::Export(source, bundle);
	UAM_ASSERT(exported.ok && exported.errors.empty() && !exported.degraded);
	UAM_ASSERT_EQ(exported.exported_count, std::size_t{1});
	const auto imported = uam::LocalChatBundleService::Import(target, bundle);
	UAM_ASSERT(imported.ok && imported.errors.empty() && !imported.degraded);
	UAM_ASSERT_EQ(imported.imported_count, std::size_t{1});
	UAM_ASSERT_EQ(imported.renamed_count, std::size_t{0});
	UAM_ASSERT_EQ(imported.items.size(), std::size_t{1});
	UAM_ASSERT(imported.items.front().imported);
	UAM_ASSERT_EQ(imported.items.front().imported_id, chat.id);
	AssertBundleNativeImport(source, target, chat, imported.items.front().imported_id);
	UAM_ASSERT_EQ(BundleFileSnapshot(source), before);
}

UAM_TEST(LocalChatBundleNativeOriginalsRebindToExactCollisionId)
{
	TempDir temp("uam-bundle-native-original-collision");
	const auto source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	const auto chat = SaveBundleNativeOriginals(source);
	const auto existing = SaveBundleNativeOriginals(target, true);
	auto reserved = existing;
	reserved.id += "--imported";
	reserved.messages.front().attachments.clear();
	reserved.acp_queued_prompts.clear();
	UAM_ASSERT(ChatRepository::SaveChat(target, reserved));
	const auto before_source = BundleFileSnapshot(source), before_target = BundleFileSnapshot(target);
	UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
	const auto imported = uam::LocalChatBundleService::Import(target, bundle);
	UAM_ASSERT(imported.ok && imported.errors.empty() && !imported.degraded);
	UAM_ASSERT_EQ(imported.imported_count, std::size_t{1});
	UAM_ASSERT_EQ(imported.renamed_count, std::size_t{1});
	UAM_ASSERT_EQ(imported.items.size(), std::size_t{1});
	UAM_ASSERT(imported.items.front().imported && imported.items.front().renamed);
	UAM_ASSERT_EQ(imported.items.front().source_id, chat.id);
	UAM_ASSERT_EQ(imported.items.front().imported_id, chat.id + "--imported-2");
	AssertBundleNativeImport(source, target, chat, imported.items.front().imported_id);
	for (const auto& [file, bytes] : before_target) UAM_ASSERT_EQ(ReadFile(target / file), bytes);
	const auto& old = existing.messages.front().attachments.front();
	AssertBundleOriginal(target, existing.id, old, old, "existing destination original");
	const auto& old_queue = existing.acp_queued_prompts.front().attachments.front();
	AssertBundleOriginal(target, existing.id, old_queue, old_queue, "existing queued original");
	UAM_ASSERT_EQ(BundleFileSnapshot(source), before_source);
}

UAM_TEST(LocalChatBundleNativeOriginalExportRejectsMissingOrCorruptOwnedBytes)
{
	for (const bool missing : {false, true})
	{
		TempDir temp("uam-bundle-native-original-invalid-source");
		const auto source = temp.root / "source", bundle = temp.root / "bundle";
		const auto chat = SaveBundleNativeOriginals(source);
		const auto original = FindBundleOriginalFile(source, std::string("\0Q\0R\xff", 5));
		if (missing) UAM_ASSERT(fs::remove(original));
		else UAM_ASSERT(uam::io::WriteTextFile(original, std::string("\0Q\0R\xfe", 5))); // Same size, wrong digest.
		const auto before = BundleFileSnapshot(source);
		const auto exported = uam::LocalChatBundleService::Export(source, bundle);
		UAM_ASSERT(!exported.ok && !exported.errors.empty());
		UAM_ASSERT_EQ(exported.exported_count, std::size_t{0});
		UAM_ASSERT(!fs::exists(bundle / "manifest.json"));
		UAM_ASSERT(!fs::exists(AppPaths::UamChatFilePath(bundle, chat.id)));
		UAM_ASSERT_EQ(BundleFileSnapshot(source), before);
	}
}

UAM_TEST(LocalChatBundleNativeOriginalImportRejectsMissingOrCorruptBeforePublication)
{
	for (const bool missing : {false, true})
	{
		TempDir temp("uam-bundle-native-original-invalid-bundle");
		const auto source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
		const auto chat = SaveBundleNativeOriginals(source);
		auto earlier = chat;
		earlier.id = "aaa-valid-transcript-before-invalid-original";
		earlier.messages.front().attachments.clear();
		earlier.acp_queued_prompts.clear();
		UAM_ASSERT(ChatRepository::SaveChat(source, earlier));
		const auto existing = SaveBundleNativeOriginals(target, true);
		UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
		const auto original = FindBundleOriginalFile(bundle, std::string("\0Q\0R\xff", 5));
		if (missing) UAM_ASSERT(fs::remove(original));
		else UAM_ASSERT(uam::io::WriteTextFile(original, std::string("\0Q\0R\xfe", 5)));
		const auto before_source = BundleFileSnapshot(source), before_target = BundleFileSnapshot(target);
		const auto imported = uam::LocalChatBundleService::Import(target, bundle);
		UAM_ASSERT(!imported.ok && !imported.errors.empty());
		UAM_ASSERT_EQ(imported.imported_count, std::size_t{0});
		for (const auto& item : imported.items) UAM_ASSERT(!item.imported);
		UAM_ASSERT_EQ(BundleFileSnapshot(target), before_target);
		UAM_ASSERT_EQ(BundleFileSnapshot(source), before_source);
		const auto& old = existing.messages.front().attachments.front();
		AssertBundleOriginal(target, existing.id, old, old, "existing destination original");
	}
}

UAM_TEST(LocalChatBundleOpaqueNativeUrisRoundTripWithoutAcquiringAuthority)
{
	TempDir temp("uam-bundle-opaque-native-uri");
	const auto source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	ChatSession chat;
	chat.id = "portable-opaque-uri";
	chat.provider_id = "gemini-cli";
	chat.native_session_id = "source-native-session";
	chat.workspace_directory = source.string();
	chat.messages.push_back(Message{MessageRole::Assistant, "Recorded provider reference"});
	for (const std::string uri : {"file:///never-authorized/provider-document.pdf", "provider://opaque/session/part?reference=only", "https://provider.invalid/original.pdf"})
	{
		MessageAttachment a;
		a.id = "uri-" + std::to_string(chat.messages.front().attachments.size());
		a.name = "Opaque original reference";
		a.kind = "file";
		a.mime_type = "application/pdf";
		a.source = AttachmentSource::ProviderUri;
		a.source_uri = uri;
		a.origin_execution_host_id = "recorded-remote-origin";
		a.native_part_key = "v1:native-session/message/" + a.id;
		a.native_tool_call_id = "recorded-uri-tool";
		a.native_source_field = "toolCalls/recorded-uri-tool/result/0";
		chat.messages.front().attachments.push_back(std::move(a));
	}
	UAM_ASSERT(ChatRepository::SaveChat(source, chat));
	const auto before = BundleFileSnapshot(source);
	const auto exported = uam::LocalChatBundleService::Export(source, bundle);
	UAM_ASSERT(exported.ok && exported.errors.empty());
	const auto imported = uam::LocalChatBundleService::Import(target, bundle);
	UAM_ASSERT(imported.ok && imported.errors.empty());
	UAM_ASSERT_EQ(imported.imported_count, std::size_t{1});
	const auto loaded = ChatRepository::LoadLocalChat(target, chat.id);
	UAM_ASSERT(loaded && loaded->imported_read_only);
	UAM_ASSERT_EQ(loaded->messages, chat.messages);
	UAM_ASSERT(loaded->native_session_id.empty() && loaded->workspace_directory == chat.workspace_directory);
	UAM_ASSERT(!loaded->uam_control_enabled && loaded->acp_queued_prompts.empty());
	UAM_ASSERT(!fs::exists(target / std::string(bundle_assets::kStoreDirectory)));
	UAM_ASSERT_EQ(BundleFileSnapshot(source), before);
}
#endif

#if defined(__APPLE__) || defined(_WIN32)
UAM_TEST(LocalChatBundlePassiveNativeOriginalsSurviveReexportAndReimport)
{
	TempDir temp("uam-bundle-passive-native-reexport");
	const auto source = temp.root / "source", first = temp.root / "first", second = temp.root / "second";
	const auto first_bundle = temp.root / "first-bundle", second_bundle = temp.root / "second-bundle";
	const auto chat = SaveBundleNativeOriginals(source);
	const auto source_before = BundleFileSnapshot(source);
	UAM_ASSERT(uam::LocalChatBundleService::Export(source, first_bundle).ok);
	const auto initial = uam::LocalChatBundleService::Import(first, first_bundle);
	UAM_ASSERT(initial.ok && initial.imported_count == 1 && initial.items.size() == 1);
	AssertBundleNativeImport(source, first, chat, initial.items.front().imported_id);
	const auto passive_before = BundleFileSnapshot(first);
	const auto exported = uam::LocalChatBundleService::Export(first, second_bundle);
	UAM_ASSERT(exported.ok && exported.exported_count == 1 && exported.errors.empty());
	const auto imported = uam::LocalChatBundleService::Import(second, second_bundle);
	UAM_ASSERT(imported.ok && imported.imported_count == 1 && imported.items.size() == 1 && imported.errors.empty());
	AssertBundleNativeImport(source, second, chat, imported.items.front().imported_id);
	UAM_ASSERT_EQ(BundleFileSnapshot(first), passive_before);
	UAM_ASSERT_EQ(BundleFileSnapshot(source), source_before);
}
#endif

#if defined(__APPLE__) || defined(_WIN32)
UAM_TEST(LocalChatBundlePassiveNativeArchiveSurvivesLoadedAndUnloadedMetadataSaves)
{
	for (const bool include_messages : {true, false})
	{
		TempDir temp("uam-bundle-passive-native-metadata-save");
		const auto source = temp.root / "source", first = temp.root / "first", second = temp.root / "second";
		const auto first_bundle = temp.root / "first-bundle", second_bundle = temp.root / "second-bundle";
		const auto chat = SaveBundleNativeOriginals(source);
		const auto source_before = BundleFileSnapshot(source);
		UAM_ASSERT(uam::LocalChatBundleService::Export(source, first_bundle).ok);
		const auto initial = uam::LocalChatBundleService::Import(first, first_bundle);
		UAM_ASSERT(initial.ok && initial.imported_count == 1 && initial.items.size() == 1);
		const auto id = initial.items.front().imported_id;
		AssertBundleNativeImport(source, first, chat, id);
		const auto primary = AppPaths::UamChatFilePath(first, id);
		const auto archive_before = nlohmann::json::parse(ReadFile(primary)).at("acp_queued_prompts");
		UAM_ASSERT_EQ(archive_before.size(), std::size_t{1});
		auto passive = ChatRepository::LoadLocalChat(first, id, include_messages);
		UAM_ASSERT(passive && passive->imported_read_only && passive->acp_queued_prompts.empty());
		UAM_ASSERT_EQ(passive->messages_loaded, include_messages);
		passive->title = "Renamed passive transcript";
		passive->pinned = true;
		// Public generic metadata persistence, as used by rename/pin consumers.
		UAM_ASSERT(ChatRepository::SaveChat(first, *passive));
		const auto saved = nlohmann::json::parse(ReadFile(primary));
		UAM_ASSERT_EQ(saved.at("acp_queued_prompts"), archive_before);
		for (const bool load_messages : {false, true})
		{
			const auto reloaded = ChatRepository::LoadLocalChat(first, id, load_messages);
			UAM_ASSERT(reloaded && reloaded->imported_read_only && reloaded->pinned);
			UAM_ASSERT_EQ(reloaded->title, std::string("Renamed passive transcript"));
			UAM_ASSERT(reloaded->acp_queued_prompts.empty() && reloaded->acp_dispatched_queued_prompt_count == 0);
		}
		AssertBundleNativeImport(source, first, chat, id);
		const auto first_before = BundleFileSnapshot(first);
		const auto exported = uam::LocalChatBundleService::Export(first, second_bundle);
		UAM_ASSERT(exported.ok && exported.exported_count == 1 && exported.errors.empty());
		const auto imported = uam::LocalChatBundleService::Import(second, second_bundle);
		UAM_ASSERT(imported.ok && imported.imported_count == 1 && imported.items.size() == 1 && imported.errors.empty());
		AssertBundleNativeImport(source, second, chat, imported.items.front().imported_id);
		UAM_ASSERT_EQ(BundleFileSnapshot(first), first_before);
		UAM_ASSERT_EQ(BundleFileSnapshot(source), source_before);
	}
}

UAM_TEST(LocalChatBundleEqualOriginalGenerationsPreserveDistinctAssociationsAcrossTwoHops)
{
	TempDir temp("uam-bundle-equal-native-generations");
	const auto source = temp.root / "source", first = temp.root / "first", second = temp.root / "second";
	const auto first_bundle = temp.root / "first-bundle", second_bundle = temp.root / "second-bundle";
	fs::create_directories(source);
	ChatSession chat;
	chat.id = "equal-generation-originals";
	chat.provider_id = "gemini-cli";
	chat.title = "Equal originals with different provenance";
	chat.created_at = "2026-10-16T12:00:00Z";
	chat.updated_at = chat.created_at;
	chat.messages.push_back(Message{MessageRole::Assistant, "Recorded message original"});
	UAM_ASSERT(ChatRepository::SaveChat(source, chat));
	auto message_part = BundlePendingOriginal(BundlePngBytes(), "image/png", "equal-message-part");
	auto queue_part = BundlePendingOriginal(BundlePngBytes(), "image/png", "equal-queue-part");
	std::string error;
	auto message_batch = bundle_assets::PreparedBatch::Prepare(source, chat.id, {message_part.native_inline_payload}, error);
	UAM_ASSERT(message_batch && error.empty());
	auto queue_batch = bundle_assets::PreparedBatch::Prepare(source, chat.id, {queue_part.native_inline_payload}, error);
	UAM_ASSERT(queue_batch && error.empty());
	UAM_ASSERT(message_batch->Receipt().generation != queue_batch->Receipt().generation);
	const auto make_owned = [](MessageAttachment& part, const bundle_assets::AssetReference& reference)
	{
		part.source = AttachmentSource::OwnedNativeAsset;
		part.native_asset_key = reference.key;
		part.native_inline_payload.reset();
	};
	make_owned(message_part, message_batch->Assets().front());
	make_owned(queue_part, queue_batch->Assets().front());
	UAM_ASSERT(message_part.native_asset_key != queue_part.native_asset_key);
	UAM_ASSERT_EQ(message_part.mime_type, queue_part.mime_type);
	UAM_ASSERT_EQ(message_part.content_digest, queue_part.content_digest);
	UAM_ASSERT(message_part.native_part_key != queue_part.native_part_key);
	UAM_ASSERT(message_part.native_tool_call_id != queue_part.native_tool_call_id);
	chat.messages.front().attachments.push_back(message_part);
	uam::AcpQueuedUserPromptState prompt;
	prompt.id = "equal-original-archived-queue";
	prompt.text = "Separate queued association to the same original bytes";
	prompt.attachments.push_back(queue_part);
	chat.acp_queued_prompts.push_back(prompt);
	UAM_ASSERT(message_batch->MarkPublicationAttempted(error));
	UAM_ASSERT(queue_batch->MarkPublicationAttempted(error));
	UAM_ASSERT(ChatRepository::SaveChat(source, chat)); // Actual primary ACK for both generations.
	UAM_ASSERT(message_batch->MarkPublished(error));
	UAM_ASSERT(queue_batch->MarkPublished(error));
	AssertBundleOriginal(source, chat.id, message_part, message_part, BundlePngBytes());
	AssertBundleOriginal(source, chat.id, queue_part, queue_part, BundlePngBytes());
	const auto source_before = BundleFileSnapshot(source);
	ChatSession sentinel;
	sentinel.id = "preserved-first-destination";
	sentinel.messages.push_back(Message{MessageRole::User, "Keep this destination record"});
	UAM_ASSERT(ChatRepository::SaveChat(first, sentinel));
	sentinel.id = "preserved-second-destination";
	UAM_ASSERT(ChatRepository::SaveChat(second, sentinel));
	const auto first_before = BundleFileSnapshot(first), second_before = BundleFileSnapshot(second);
	const auto assert_import = [&](const fs::path& root, const std::string& id)
	{
		const auto loaded = ChatRepository::LoadLocalChat(root, id);
		UAM_ASSERT(loaded && loaded->imported_read_only && loaded->acp_queued_prompts.empty());
		UAM_ASSERT(loaded->native_session_id.empty() && loaded->workspace_directory == chat.workspace_directory);
		UAM_ASSERT_EQ(loaded->messages.size(), std::size_t{1});
		UAM_ASSERT_EQ(loaded->messages.front().attachments.size(), std::size_t{1});
		const auto& actual_message = loaded->messages.front().attachments.front();
		AssertBundleOriginal(root, id, message_part, actual_message, BundlePngBytes());
		auto normalized_messages = loaded->messages;
		normalized_messages.front().attachments.front().native_asset_key = message_part.native_asset_key;
		UAM_ASSERT_EQ(normalized_messages, chat.messages);
		const auto archive = ChatRepository::ParseArchivalQueuedPrompts(ReadFile(AppPaths::UamChatFilePath(root, id)), id);
		UAM_ASSERT(archive && archive->size() == 1 && archive->front().attachments.size() == 1);
		UAM_ASSERT_EQ(archive->front().id, prompt.id);
		UAM_ASSERT_EQ(archive->front().text, prompt.text);
		const auto& actual_queue = archive->front().attachments.front();
		AssertBundleOriginal(root, id, queue_part, actual_queue, BundlePngBytes());
		UAM_ASSERT(actual_message.native_part_key != actual_queue.native_part_key);
		UAM_ASSERT(actual_message.native_tool_call_id != actual_queue.native_tool_call_id);
	};
	const auto exported = uam::LocalChatBundleService::Export(source, first_bundle);
	UAM_ASSERT(exported.ok && exported.exported_count == 1 && exported.errors.empty());
	const auto initial = uam::LocalChatBundleService::Import(first, first_bundle);
	UAM_ASSERT(initial.ok && initial.imported_count == 1 && initial.items.size() == 1 && initial.errors.empty());
	const auto first_id = initial.items.front().imported_id;
	assert_import(first, first_id);
	for (const auto& [file, bytes] : first_before) UAM_ASSERT_EQ(ReadFile(first / file), bytes);
	const auto passive_before = BundleFileSnapshot(first);
	const auto reexported = uam::LocalChatBundleService::Export(first, second_bundle);
	UAM_ASSERT(reexported.ok && reexported.exported_count == 2 && reexported.errors.empty());
	const auto imported = uam::LocalChatBundleService::Import(second, second_bundle);
	UAM_ASSERT(imported.ok && imported.imported_count == 2 && imported.items.size() == 2 && imported.errors.empty());
	const auto item = std::find_if(imported.items.begin(), imported.items.end(), [&](const auto& candidate)
	    { return candidate.source_id == first_id; });
	UAM_ASSERT(item != imported.items.end() && item->imported);
	assert_import(second, item->imported_id);
	for (const auto& [file, bytes] : second_before) UAM_ASSERT_EQ(ReadFile(second / file), bytes);
	UAM_ASSERT_EQ(BundleFileSnapshot(first), passive_before);
	UAM_ASSERT_EQ(BundleFileSnapshot(source), source_before);
}
#endif

#include "common/chat/chat_message_page_index.h"

#if defined(__APPLE__) || defined(_WIN32)
UAM_TEST(LocalChatBundlePassiveArchiveUnknownAndStaleSavesPreservePrimary)
{
	TempDir temp("uam-bundle-passive-archive-authority");
	const auto source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	const auto original = SaveBundleNativeOriginals(source);
	UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
	UAM_ASSERT(uam::LocalChatBundleService::Import(target, bundle).ok);
	const auto primary = AppPaths::UamChatFilePath(target, original.id);
	const auto archive_before = nlohmann::json::parse(ReadFile(primary)).at("acp_queued_prompts");
	auto unknown = ChatRepository::LoadLocalChat(target, original.id);
	UAM_ASSERT(unknown && unknown->passive_queued_prompt_archive);
	unknown->passive_queued_prompt_archive.reset();
	unknown->title = "Unknown archive must preserve the authoritative primary";
	UAM_ASSERT(ChatRepository::SaveChat(target, *unknown));
	UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(primary)).at("acp_queued_prompts"), archive_before);
	auto stale = ChatRepository::LoadLocalChat(target, original.id);
	UAM_ASSERT(stale && stale->acp_queued_prompts.empty());
	auto changed = nlohmann::json::parse(ReadFile(primary));
	changed["acp_queued_prompts"][0]["text"] = "Different stale archive content";
	stale->passive_queued_prompt_archive = ChatRepository::ParsePassiveQueuedPromptArchive(changed.dump(), stale->id);
	UAM_ASSERT(stale->passive_queued_prompt_archive);
	const auto before_rejection = ReadFile(primary);
	UAM_ASSERT(!ChatRepository::SaveChat(target, *stale));
	UAM_ASSERT(!ChatRepository::PrepareChatSave(target, *stale));
	UAM_ASSERT_EQ(ReadFile(primary), before_rejection);
	auto current = ChatRepository::LoadLocalChat(target, original.id);
	UAM_ASSERT(current);
	auto prepared = ChatRepository::PrepareChatSave(target, *current);
	UAM_ASSERT(prepared);
	current->title = "A newer primary defeats previously prepared metadata";
	UAM_ASSERT(ChatRepository::SaveChat(target, *current));
	const auto newer = ReadFile(primary);
	UAM_ASSERT(!ChatRepository::PublishPreparedChatSave(prepared));
	UAM_ASSERT_EQ(ReadFile(primary), newer);
	AssertBundleNativeImport(source, target, original, original.id);
}

UAM_TEST(LocalChatBundlePassiveArchivePagingHydrationAndFingerprints)
{
	TempDir temp("uam-bundle-passive-archive-projections");
	const auto source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	const auto original = SaveBundleNativeOriginals(source);
	UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
	UAM_ASSERT(uam::LocalChatBundleService::Import(target, bundle).ok);
	const auto summary = ChatRepository::LoadLocalChat(target, original.id, false);
	UAM_ASSERT(summary && summary->passive_queued_prompt_archive && summary->acp_queued_prompts.empty());
	auto copied = *summary;
	UAM_ASSERT_EQ(copied.passive_queued_prompt_archive.get(), summary->passive_queued_prompt_archive.get());
	copied.passive_queued_prompt_archive = ChatRepository::ParsePassiveQueuedPromptArchive(
	    ReadFile(AppPaths::UamChatFilePath(target, original.id)), original.id);
	UAM_ASSERT(copied.passive_queued_prompt_archive.get() != summary->passive_queued_prompt_archive.get());
	UAM_ASSERT_EQ(ChatRepository::ChatMetadataFingerprint(target, copied), ChatRepository::ChatMetadataFingerprint(target, *summary));
	const auto page = ChatRepository::ReadMessagePage(target, *summary, 1);
	UAM_ASSERT(page && page->chat.passive_queued_prompt_archive && page->chat.acp_queued_prompts.empty());
	UAM_ASSERT(ChatRepository::MatchesMessagePage(*summary, *page));
	UAM_ASSERT_EQ(page->chat.passive_queued_prompt_archive->canonical_prompts_json, summary->passive_queued_prompt_archive->canonical_prompts_json);
	auto known_empty = *summary;
	known_empty.passive_queued_prompt_archive = ChatRepository::ParsePassiveQueuedPromptArchive(nlohmann::json{{"id", original.id}}.dump(), original.id);
	UAM_ASSERT(known_empty.passive_queued_prompt_archive);
	UAM_ASSERT(ChatRepository::ChatMetadataFingerprint(target, known_empty) != ChatRepository::ChatMetadataFingerprint(target, *summary));
	UAM_ASSERT_EQ(ChatRepository::QueueAdmissionFingerprint(known_empty), ChatRepository::QueueAdmissionFingerprint(*summary));
	UAM_ASSERT(!ChatRepository::MatchesMessagePage(known_empty, *page));
	UAM_ASSERT(!ChatRepository::HydrateChatMessages(target, known_empty));
	auto unknown = known_empty;
	unknown.passive_queued_prompt_archive.reset();
	UAM_ASSERT(ChatRepository::ChatMetadataFingerprint(target, unknown) != ChatRepository::ChatMetadataFingerprint(target, known_empty));
	UAM_ASSERT(ChatRepository::HydrateChatMessages(target, unknown));
	UAM_ASSERT(unknown.passive_queued_prompt_archive && unknown.acp_queued_prompts.empty());
	UAM_ASSERT_EQ(unknown.passive_queued_prompt_archive->canonical_prompts_json, summary->passive_queued_prompt_archive->canonical_prompts_json);
	auto adopted = *summary;
	adopted.passive_queued_prompt_archive.reset();
	auto full = ChatRepository::LoadLocalChat(target, original.id);
	UAM_ASSERT(full && ChatRepository::AdoptHydratedMessagesIfUnchanged(adopted, std::move(*full), summary->persisted_message_count, summary->persisted_messages_digest));
	UAM_ASSERT(adopted.passive_queued_prompt_archive && adopted.acp_queued_prompts.empty());
	auto active = adopted;
	active.imported_read_only = false;
	const auto primary = AppPaths::UamChatFilePath(target, original.id);
	const auto before = ReadFile(primary);
	UAM_ASSERT(!ChatRepository::SaveChat(target, active));
	UAM_ASSERT_EQ(ReadFile(primary), before);
}

UAM_TEST(LocalChatBundlePassiveArchiveCodecPreservesRawMetadataAndBounds)
{
	TempDir temp("uam-bundle-passive-archive-codec");
	const auto source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	const auto original = SaveBundleNativeOriginals(source);
	auto canonical = nlohmann::json::parse(ReadFile(AppPaths::UamChatFilePath(source, original.id)));
	canonical["acp_queued_prompts"][0]["inert_provider_metadata"] = {{"opaque", true}, {"references", {"retain", "without dispatch"}}};
	const auto archive = ChatRepository::ParsePassiveQueuedPromptArchive(canonical.dump(), original.id);
	UAM_ASSERT(archive && nlohmann::json::parse(archive->canonical_prompts_json) == canonical.at("acp_queued_prompts"));
	UAM_ASSERT(!ChatRepository::ParsePassiveQueuedPromptArchive(canonical.dump(), "foreign-owner"));
	for (int variant = 0; variant < 6; ++variant)
	{
		auto invalid = canonical;
		auto& queue = invalid["acp_queued_prompts"];
		if (variant == 0) for (int index = 1; index < 33; ++index) queue.push_back(queue[0]);
		if (variant == 1) for (int index = 1; index < 65; ++index) queue[0]["attachments"].push_back(queue[0]["attachments"][0]);
		if (variant == 2) queue[0]["text"] = std::string(2U * 1024U * 1024U + 1U, 't');
		if (variant == 3) queue[0]["attachments"][0]["nativePartKey"] = std::string(16385, 'p');
		if (variant == 4) queue[0]["attachments"][0]["inert_padding"] = std::string(1024U * 1024U, 'm');
		if (variant == 5) queue[0]["inert_padding"] = std::string(16U * 1024U * 1024U, 'a');
		UAM_ASSERT(!ChatRepository::ParsePassiveQueuedPromptArchive(invalid.dump(), original.id));
	}
	UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
	const auto bundled_primary = AppPaths::UamChatFilePath(bundle, original.id);
	auto bundled = nlohmann::json::parse(ReadFile(bundled_primary));
	bundled["acp_queued_prompts"][0]["inert_provider_metadata"] = canonical["acp_queued_prompts"][0]["inert_provider_metadata"];
	const auto text = bundled.dump(2);
	UAM_ASSERT(uam::io::WriteTextFile(bundled_primary, text));
	auto manifest = nlohmann::json::parse(ReadFile(bundle / "manifest.json"));
	manifest["chats"][0]["byteSize"] = text.size();
	UAM_ASSERT(uam::io::WriteTextFile(bundle / "manifest.json", manifest.dump(2)));
	UAM_ASSERT(uam::LocalChatBundleService::Import(target, bundle).ok);
	const auto primary = AppPaths::UamChatFilePath(target, original.id);
	const auto raw_before = nlohmann::json::parse(ReadFile(primary)).at("acp_queued_prompts");
	auto passive = ChatRepository::LoadLocalChat(target, original.id);
	UAM_ASSERT(passive && passive->acp_queued_prompts.empty());
	passive->title = "Preserve inert raw provider metadata";
	UAM_ASSERT(ChatRepository::SaveChat(target, *passive));
	UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(primary)).at("acp_queued_prompts"), raw_before);
	UAM_ASSERT_EQ(raw_before[0]["inert_provider_metadata"], canonical["acp_queued_prompts"][0]["inert_provider_metadata"]);
}

UAM_TEST(LocalChatBundleLegacyPassiveArchiveUsesExplicitWorkerMigration)
{
	for (const bool no_messages : {false, true})
	for (const bool include_messages : {false, true})
	{
		TempDir temp("uam-bundle-legacy-passive-archive-migration");
		const auto source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
		const auto original = SaveBundleNativeOriginals(source);
		UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
		UAM_ASSERT(uam::LocalChatBundleService::Import(target, bundle).ok);
		const auto primary = AppPaths::UamChatFilePath(target, original.id);
		auto legacy = nlohmann::json::parse(ReadFile(primary));
		if (no_messages)
		{
			legacy.erase("messages"); // Previous loaded empty saves omitted the array.
			legacy["persisted_message_count"] = 0;
			legacy.erase("persisted_messages_digest");
		}
		UAM_ASSERT(uam::io::WriteTextFile(primary, legacy.dump(2)));
		UAM_ASSERT(fs::remove(uam::chat_pages::IndexPath(primary)));
		std::error_code error;
		fs::remove(AppPaths::UamChatSummaryFilePath(target, original.id), error);
		auto passive = ChatRepository::LoadLocalChat(target, original.id, include_messages);
		UAM_ASSERT(passive && passive->passive_queued_prompt_archive && passive->acp_queued_prompts.empty());
		passive->title = "Rename after explicit worker archive migration";
		passive->pinned = true;
		const auto before = ReadFile(primary);
		UAM_ASSERT(!ChatRepository::SaveChat(target, *passive)); // No implicit GUI transcript scan.
		UAM_ASSERT_EQ(ReadFile(primary), before);
		const auto revision = ChatRepository::ChatStorageRevision(target, original.id);
		UAM_ASSERT(revision);
		auto prepared = ChatRepository::PrepareChatSave(target, *passive, *revision); // Existing worker entry point.
		UAM_ASSERT(prepared && ReadFile(primary) == before);
		UAM_ASSERT(ChatRepository::PublishPreparedChatSave(prepared));
		UAM_ASSERT(fs::is_regular_file(uam::chat_pages::IndexPath(primary)));
		passive = ChatRepository::LoadLocalChat(target, original.id, include_messages);
		UAM_ASSERT(passive && passive->acp_queued_prompts.empty());
		passive->title = "Ordinary metadata save now retains the migrated archive";
		UAM_ASSERT(ChatRepository::SaveChat(target, *passive));
		UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(primary)).at("acp_queued_prompts"), legacy.at("acp_queued_prompts"));
		const auto archive = ChatRepository::ParseArchivalQueuedPrompts(ReadFile(primary), original.id);
		UAM_ASSERT(archive && archive->size() == 1 && archive->front().attachments.size() == 1);
		const auto bytes = bundle_assets::ReadOwned(target, original.id, archive->front().attachments.front().native_asset_key);
		UAM_ASSERT(bytes.ok && bytes.bytes == std::string("\0Q\0R\xff", 5));
	}
}

UAM_TEST(LocalChatBundleNativeInventoryStillRejectsDuplicateDeclarations)
{
	TempDir temp("uam-bundle-native-duplicate-inventory");
	const auto source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	const auto original = SaveBundleNativeOriginals(source);
	UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
	auto manifest = nlohmann::json::parse(ReadFile(bundle / "manifest.json"));
	UAM_ASSERT(!manifest["chats"][0]["originals"].empty());
	manifest["chats"][0]["originals"].push_back(manifest["chats"][0]["originals"][0]);
	UAM_ASSERT(uam::io::WriteTextFile(bundle / "manifest.json", manifest.dump(2)));
	const auto imported = uam::LocalChatBundleService::Import(target, bundle);
	UAM_ASSERT(!imported.ok && imported.imported_count == 0 && !imported.errors.empty());
	UAM_ASSERT(!fs::exists(AppPaths::UamChatFilePath(target, original.id)));
}
#endif

#if defined(__APPLE__) || defined(_WIN32)
UAM_TEST(LocalChatBundlePassiveArchiveNumericValuesRemainDistinctInFactoriesAndFingerprints)
{
	TempDir temp("uam-bundle-archive-numeric-factory");
	for (const std::uint64_t sequence : {std::uint64_t{1000000000000001ULL}, std::uint64_t{9007199254740993ULL}})
	{
		nlohmann::json document = {
		    {"id", "numeric-archive-owner"},
		    {"acp_queued_prompts", nlohmann::json::array({{
		        {"id", "numeric-archival-input"}, {"text", "Inert numeric metadata"},
		        {"inert_provider_metadata", {{"sequence", sequence}}}
		    }})}
		};
		const auto wire = nlohmann::json::parse(document.dump());
		const auto& wire_value = wire.at("acp_queued_prompts").at(0).at("inert_provider_metadata").at("sequence");
		UAM_ASSERT(wire_value.is_number_integer());
		UAM_ASSERT_EQ(wire_value.get<std::uint64_t>(), sequence);
		const auto exact = ChatRepository::ParsePassiveQueuedPromptArchive(document.dump(), "numeric-archive-owner");
		UAM_ASSERT(exact);
		document["acp_queued_prompts"][0]["inert_provider_metadata"]["sequence"] = sequence - std::uint64_t{1};
		const auto adjacent = ChatRepository::ParsePassiveQueuedPromptArchive(document.dump(), "numeric-archive-owner");
		UAM_ASSERT(adjacent);
		UAM_ASSERT(exact->canonical_prompts_json != adjacent->canonical_prompts_json);
		const auto captured = nlohmann::json::parse(exact->canonical_prompts_json);
		const auto& captured_value = captured.at(0).at("inert_provider_metadata").at("sequence");
		UAM_ASSERT(captured_value.is_number_integer());
		UAM_ASSERT_EQ(captured_value.get<std::uint64_t>(), sequence);
		const auto other = nlohmann::json::parse(adjacent->canonical_prompts_json);
		UAM_ASSERT_EQ(other.at(0).at("inert_provider_metadata").at("sequence").get<std::uint64_t>(), sequence - std::uint64_t{1});
		ChatSession first;
		first.id = "numeric-archive-owner";
		first.imported_read_only = true;
		first.passive_queued_prompt_archive = exact;
		auto second = first;
		second.passive_queued_prompt_archive = adjacent;
		const auto first_fingerprint = ChatRepository::ChatMetadataFingerprint(temp.root, first);
		const auto second_fingerprint = ChatRepository::ChatMetadataFingerprint(temp.root, second);
		UAM_ASSERT(!first_fingerprint.empty() && !second_fingerprint.empty());
		UAM_ASSERT(first_fingerprint != second_fingerprint);
		UAM_ASSERT_EQ(ChatRepository::QueueAdmissionFingerprint(first), ChatRepository::QueueAdmissionFingerprint(second));
	}
}

UAM_TEST(LocalChatBundlePassiveArchiveNumericMetadataSurvivesSaveAndTwoHops)
{
	for (const std::uint64_t sequence : {std::uint64_t{1000000000000001ULL}, std::uint64_t{9007199254740993ULL}})
	{
		TempDir temp("uam-bundle-archive-numeric-two-hop");
		const auto source = temp.root / "source", first = temp.root / "first", second = temp.root / "second";
		const auto first_bundle = temp.root / "first-bundle", second_bundle = temp.root / "second-bundle";
		const auto original = SaveBundleNativeOriginals(source);
		const auto source_before = BundleFileSnapshot(source);
		UAM_ASSERT(uam::LocalChatBundleService::Export(source, first_bundle).ok);
		const auto bundled_primary = AppPaths::UamChatFilePath(first_bundle, original.id);
		auto bundled = nlohmann::json::parse(ReadFile(bundled_primary));
		bundled["acp_queued_prompts"][0]["inert_provider_metadata"] = {{"sequence", sequence}};
		const auto text = bundled.dump(2); // Lossless integer fixture, never a double literal.
		UAM_ASSERT_EQ(nlohmann::json::parse(text).at("acp_queued_prompts").at(0).at("inert_provider_metadata").at("sequence").get<std::uint64_t>(), sequence);
		UAM_ASSERT(uam::io::WriteTextFile(bundled_primary, text));
		auto manifest = nlohmann::json::parse(ReadFile(first_bundle / "manifest.json"));
		manifest["chats"][0]["byteSize"] = text.size();
		UAM_ASSERT(uam::io::WriteTextFile(first_bundle / "manifest.json", manifest.dump(2)));
		const auto assert_numeric_archive = [&](const fs::path& root, const std::string& id)
		{
			for (const auto& path : {AppPaths::UamChatFilePath(root, id), AppPaths::UamChatSummaryFilePath(root, id)})
			{
				const auto raw = nlohmann::json::parse(ReadFile(path));
				const auto& value = raw.at("acp_queued_prompts").at(0).at("inert_provider_metadata").at("sequence");
				UAM_ASSERT(value.is_number_integer());
				UAM_ASSERT_EQ(value.get<std::uint64_t>(), sequence);
			}
			for (const bool include_messages : {false, true})
			{
				const auto passive = ChatRepository::LoadLocalChat(root, id, include_messages);
				UAM_ASSERT(passive && passive->imported_read_only && passive->passive_queued_prompt_archive);
				UAM_ASSERT(passive->acp_queued_prompts.empty() && !passive->acp_queue_held && passive->acp_dispatched_queued_prompt_count == 0);
				const auto captured = nlohmann::json::parse(passive->passive_queued_prompt_archive->canonical_prompts_json);
				UAM_ASSERT(captured.at(0).at("inert_provider_metadata").at("sequence").is_number_integer());
				UAM_ASSERT_EQ(captured.at(0).at("inert_provider_metadata").at("sequence").get<std::uint64_t>(), sequence);
			}
			AssertBundleNativeImport(source, root, original, id);
		};
		const auto initial = uam::LocalChatBundleService::Import(first, first_bundle);
		UAM_ASSERT(initial.ok && initial.imported_count == 1 && initial.items.size() == 1 && initial.errors.empty());
		const auto id = initial.items.front().imported_id;
		assert_numeric_archive(first, id);
		auto selected = ChatRepository::LoadLocalChat(first, id, false);
		UAM_ASSERT(selected);
		selected->last_opened_at = "2026-10-17T12:10:00Z";
		UAM_ASSERT(ChatRepository::SaveLastOpenedAt(first, *selected));
		assert_numeric_archive(first, id);
		selected->last_opened_at = "2026-10-17T12:11:00Z";
		const auto prepared_selection = ChatRepository::PrepareLastOpenedAt(first, *selected);
		UAM_ASSERT(prepared_selection && ChatRepository::PublishPreparedChatSave(prepared_selection));
		assert_numeric_archive(first, id);
		const auto primary = AppPaths::UamChatFilePath(first, id);
		auto stale_document = nlohmann::json::parse(ReadFile(primary));
		stale_document["acp_queued_prompts"][0]["inert_provider_metadata"]["sequence"] = sequence - std::uint64_t{1};
		auto stale = ChatRepository::LoadLocalChat(first, id);
		UAM_ASSERT(stale);
		stale->passive_queued_prompt_archive = ChatRepository::ParsePassiveQueuedPromptArchive(stale_document.dump(), id);
		UAM_ASSERT(stale->passive_queued_prompt_archive);
		const auto before_stale_save = ReadFile(primary);
		UAM_ASSERT(!ChatRepository::SaveChat(first, *stale));
		UAM_ASSERT_EQ(ReadFile(primary), before_stale_save);
		for (const bool include_messages : {true, false})
		{
			auto passive = ChatRepository::LoadLocalChat(first, id, include_messages);
			UAM_ASSERT(passive && passive->acp_queued_prompts.empty());
			passive->title = include_messages ? "Numeric archive loaded rename" : "Numeric archive metadata rename";
			passive->pinned = true;
			UAM_ASSERT(ChatRepository::SaveChat(first, *passive));
			assert_numeric_archive(first, id);
		}
		const auto passive_before = BundleFileSnapshot(first);
		const auto exported = uam::LocalChatBundleService::Export(first, second_bundle);
		UAM_ASSERT(exported.ok && exported.exported_count == 1 && exported.errors.empty());
		const auto second_wire = nlohmann::json::parse(ReadFile(AppPaths::UamChatFilePath(second_bundle, id)));
		UAM_ASSERT_EQ(second_wire.at("acp_queued_prompts").at(0).at("inert_provider_metadata").at("sequence").get<std::uint64_t>(), sequence);
		const auto imported = uam::LocalChatBundleService::Import(second, second_bundle);
		UAM_ASSERT(imported.ok && imported.imported_count == 1 && imported.items.size() == 1 && imported.errors.empty());
		assert_numeric_archive(second, imported.items.front().imported_id);
		UAM_ASSERT_EQ(BundleFileSnapshot(first), passive_before);
		UAM_ASSERT_EQ(BundleFileSnapshot(source), source_before);
	}
}

UAM_TEST(LocalChatBundleIndexedLegacyQueueIdsConvertToPassiveWithoutArchiveRewrite)
{
	for (const bool duplicate_ids : {false, true})
	{
		TempDir temp("uam-bundle-indexed-legacy-id-conversion");
		const auto root = temp.root / "active", bundle = temp.root / "bundle", target = temp.root / "target";
		ChatSession active;
		active.id = "indexed-legacy-queue-conversion";
		active.provider_id = "codex-cli";
		active.created_at = "2026-10-17T12:00:00Z";
		active.updated_at = active.created_at;
		active.messages.push_back(Message{MessageRole::User, "Retain indexed active history"});
		uam::AcpQueuedUserPromptState prompt;
		prompt.id = duplicate_ids ? "repeated-legacy-id" : "";
		prompt.text = "Raw legacy queue identity must remain archival authority";
		active.acp_queued_prompts.push_back(prompt);
		if (duplicate_ids)
		{
			prompt.text = "Distinct second row with the same raw legacy identity";
			active.acp_queued_prompts.push_back(prompt);
		}
		active.acp_queue_held = true;
		active.acp_dispatched_queued_prompt_count = 1;
		UAM_ASSERT(ChatRepository::SaveChat(root, active));
		const auto prepared = ChatRepository::PrepareChatSave(root, active);
		UAM_ASSERT(prepared && ChatRepository::PublishPreparedChatSave(prepared));
		const auto primary = AppPaths::UamChatFilePath(root, active.id);
		const auto raw = nlohmann::json::parse(ReadFile(primary));
		const auto raw_archive = raw.at("acp_queued_prompts");
		UAM_ASSERT_EQ(raw_archive.at(0).at("id").get<std::string>(), active.acp_queued_prompts.front().id);
		if (duplicate_ids) UAM_ASSERT_EQ(raw_archive.at(0).at("id"), raw_archive.at(1).at("id"));
		auto loaded = ChatRepository::LoadLocalChat(root, active.id);
		UAM_ASSERT(loaded && !loaded->imported_read_only && !loaded->passive_queued_prompt_archive);
		UAM_ASSERT_EQ(loaded->acp_queued_prompts.size(), active.acp_queued_prompts.size());
		UAM_ASSERT(loaded->acp_queue_held && loaded->acp_dispatched_queued_prompt_count == 1);
		const auto normalized_row = duplicate_ids ? std::size_t{1} : std::size_t{0};
		UAM_ASSERT(loaded->acp_queued_prompts.at(normalized_row).id != raw_archive.at(normalized_row).at("id").get<std::string>());
		const auto revision = ChatRepository::ChatStorageRevision(root, active.id);
		UAM_ASSERT(revision);
		const auto index = uam::chat_pages::ReadIndex(uam::chat_pages::IndexPath(primary), *revision);
		UAM_ASSERT(index && index->attachment_owner == active.id && index->message_count == 1);
		loaded->imported_read_only = true;
		UAM_ASSERT(ChatRepository::SaveChat(root, *loaded)); // Must pass with a CURRENT index, independent of migration.
		UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(primary)).at("acp_queued_prompts"), raw_archive);
		for (const bool include_messages : {false, true})
		{
			const auto passive = ChatRepository::LoadLocalChat(root, active.id, include_messages);
			UAM_ASSERT(passive && passive->imported_read_only && passive->passive_queued_prompt_archive);
			UAM_ASSERT(passive->acp_queued_prompts.empty() && !passive->acp_queue_held && passive->acp_dispatched_queued_prompt_count == 0);
			UAM_ASSERT_EQ(nlohmann::json::parse(passive->passive_queued_prompt_archive->canonical_prompts_json), raw_archive);
		}
		UAM_ASSERT(uam::LocalChatBundleService::Export(root, bundle).ok);
		UAM_ASSERT(uam::LocalChatBundleService::Import(target, bundle).ok);
		UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(AppPaths::UamChatFilePath(target, active.id))).at("acp_queued_prompts"), raw_archive);
	}
}
#endif

#if defined(__APPLE__) || defined(_WIN32)
UAM_TEST(LocalChatBundlePassiveArchiveStreamedImportRetainsMessagesAndNumericMetadata)
{
	TempDir temp("uam-bundle-passive-streamed-archive");
	ChatSession metadata;
	metadata.id = "passive-streamed-numeric-archive";
	metadata.provider_id = "codex-cli";
	metadata.imported_read_only = true;
	const std::uint64_t sequence = 9007199254740993ULL;
	const nlohmann::json canonical = {
	    {"id", metadata.id},
	    {"acp_queued_prompts", nlohmann::json::array({{
	        {"id", "inert-streamed-input"}, {"text", "Remain an archive"},
	        {"inert_provider_metadata", {{"sequence", sequence}}}
	    }})}
	};
	metadata.passive_queued_prompt_archive = ChatRepository::ParsePassiveQueuedPromptArchive(canonical.dump(), metadata.id);
	UAM_ASSERT(metadata.passive_queued_prompt_archive);
	const std::vector<Message> messages = {
	    Message{MessageRole::User, "Keep the first streamed message"},
	    Message{MessageRole::Assistant, "Keep the second streamed message"}
	};
	const auto prepared = ChatRepository::PrepareImportedChatSave(temp.root, metadata,
	    [&](const std::function<bool(const Message&)>& emit, ChatSession&)
	    {
	        for (const auto& message : messages) if (!emit(message)) return false;
	        return true;
	    });
	UAM_ASSERT(prepared && ChatRepository::PublishPreparedChatSave(prepared));
	const auto loaded = ChatRepository::LoadLocalChat(temp.root, metadata.id);
	UAM_ASSERT(loaded && loaded->messages_loaded && loaded->imported_read_only);
	UAM_ASSERT_EQ(loaded->messages.size(), messages.size());
	for (std::size_t index = 0; index < messages.size(); ++index)
	{
		UAM_ASSERT_EQ(loaded->messages[index].role, messages[index].role);
		UAM_ASSERT_EQ(loaded->messages[index].content, messages[index].content);
	}
	UAM_ASSERT(loaded->acp_queued_prompts.empty() && !loaded->acp_queue_held && loaded->acp_dispatched_queued_prompt_count == 0);
	UAM_ASSERT(loaded->passive_queued_prompt_archive);
	UAM_ASSERT_EQ(nlohmann::json::parse(loaded->passive_queued_prompt_archive->canonical_prompts_json), canonical.at("acp_queued_prompts"));
	for (const auto& path : {AppPaths::UamChatFilePath(temp.root, metadata.id), AppPaths::UamChatSummaryFilePath(temp.root, metadata.id)})
	{
		const auto document = nlohmann::json::parse(ReadFile(path));
		const auto& value = document.at("acp_queued_prompts").at(0).at("inert_provider_metadata").at("sequence");
		UAM_ASSERT(value.is_number_integer());
		UAM_ASSERT_EQ(value.get<std::uint64_t>(), sequence);
	}
	const auto revision = ChatRepository::ChatStorageRevision(temp.root, metadata.id);
	UAM_ASSERT(revision);
	const auto index = uam::chat_pages::ReadIndex(uam::chat_pages::IndexPath(AppPaths::UamChatFilePath(temp.root, metadata.id)), *revision);
	UAM_ASSERT(index && index->message_count == messages.size() && index->attachment_owner == metadata.id);
}
#endif

#if defined(__APPLE__) || defined(_WIN32)
UAM_TEST(LocalChatBundleEmptyActiveQueueConvertsFromOriginalAndLoadedSnapshots)
{
	for (const bool use_loaded : {false, true})
	for (const bool missing_queue_field : {false, true})
	{
		TempDir temp("uam-bundle-empty-active-conversion");
		ChatSession active;
		active.id = "empty-active-conversion";
		active.provider_id = "codex-cli";
		active.messages.push_back(Message{MessageRole::User, "Retain active history without queued inputs"});
		UAM_ASSERT(ChatRepository::SaveChat(temp.root, active));
		const auto primary = AppPaths::UamChatFilePath(temp.root, active.id);
		UAM_ASSERT(!fs::exists(uam::chat_pages::IndexPath(primary)));
		if (missing_queue_field)
		{
			auto legacy = nlohmann::json::parse(ReadFile(primary));
			legacy.erase("acp_queued_prompts");
			UAM_ASSERT(uam::io::WriteTextFile(primary, legacy.dump(2)));
			std::error_code error;
			fs::remove(AppPaths::UamChatSummaryFilePath(temp.root, active.id), error);
		}
		auto candidate = use_loaded ? ChatRepository::LoadLocalChat(temp.root, active.id) : std::optional<ChatSession>(active);
		UAM_ASSERT(candidate && !candidate->imported_read_only && candidate->acp_queued_prompts.empty() && !candidate->passive_queued_prompt_archive);
		candidate->imported_read_only = true;
		candidate->title = "Convert an empty active queue";
		UAM_ASSERT(ChatRepository::SaveChat(temp.root, *candidate));
		const auto converted = nlohmann::json::parse(ReadFile(primary));
		UAM_ASSERT(converted.at("imported_read_only").get<bool>());
		UAM_ASSERT(converted.at("acp_queued_prompts").is_array() && converted.at("acp_queued_prompts").empty());
		for (const bool include_messages : {false, true})
		{
			const auto passive = ChatRepository::LoadLocalChat(temp.root, active.id, include_messages);
			UAM_ASSERT(passive && passive->imported_read_only && passive->passive_queued_prompt_archive);
			UAM_ASSERT(passive->acp_queued_prompts.empty() && !passive->acp_queue_held && passive->acp_dispatched_queued_prompt_count == 0);
			UAM_ASSERT(nlohmann::json::parse(passive->passive_queued_prompt_archive->canonical_prompts_json).empty());
			if (include_messages)
			{
				UAM_ASSERT_EQ(passive->messages.size(), std::size_t{1});
				UAM_ASSERT_EQ(passive->messages.front().content, active.messages.front().content);
			}
		}
	}
}

UAM_TEST(LocalChatBundleUnknownPassiveArchiveAndUnprovenPolicyFailClosed)
{
	TempDir temp("uam-bundle-passive-policy-probe-guard");
	const auto source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	const auto original = SaveBundleNativeOriginals(source);
	UAM_ASSERT(uam::LocalChatBundleService::Export(source, bundle).ok);
	UAM_ASSERT(uam::LocalChatBundleService::Import(target, bundle).ok);
	const auto primary = AppPaths::UamChatFilePath(target, original.id);
	auto legacy = nlohmann::json::parse(ReadFile(primary));
	UAM_ASSERT(!legacy.at("acp_queued_prompts").empty());
	UAM_ASSERT(uam::io::WriteTextFile(primary, legacy.dump(2)));
	UAM_ASSERT(fs::remove(uam::chat_pages::IndexPath(primary)));
	std::error_code error;
	fs::remove(AppPaths::UamChatSummaryFilePath(target, original.id), error);
	auto unknown = ChatRepository::LoadLocalChat(target, original.id);
	UAM_ASSERT(unknown && unknown->imported_read_only && unknown->passive_queued_prompt_archive && unknown->acp_queued_prompts.empty());
	unknown->passive_queued_prompt_archive.reset();
	unknown->title = "Unknown is not an empty active queue";
	unknown->pinned = true;
	const auto before = BundleFileSnapshot(target);
	UAM_ASSERT(!ChatRepository::SaveChat(target, *unknown));
	UAM_ASSERT_EQ(BundleFileSnapshot(target), before);
	AssertBundleNativeImport(source, target, original, original.id);

	// An empty caller snapshot cannot erase a nonempty raw active archive.
	ChatSession active_archive;
	active_archive.id = "active-archive-with-empty-candidate";
	uam::AcpQueuedUserPromptState retained;
	retained.id = "primary-only-queued-input";
	retained.text = "Preserve raw archive despite an empty caller queue";
	active_archive.acp_queued_prompts.push_back(retained);
	const auto active_root = temp.root / "active-archive";
	UAM_ASSERT(ChatRepository::SaveChat(active_root, active_archive));
	const auto active_primary = AppPaths::UamChatFilePath(active_root, active_archive.id);
	const auto retained_archive = nlohmann::json::parse(ReadFile(active_primary)).at("acp_queued_prompts");
	active_archive.acp_queued_prompts.clear();
	active_archive.imported_read_only = true;
	UAM_ASSERT(ChatRepository::SaveChat(active_root, active_archive));
	UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(active_primary)).at("acp_queued_prompts"), retained_archive);
	const auto active_passive = ChatRepository::LoadLocalChat(active_root, active_archive.id);
	UAM_ASSERT(active_passive && active_passive->acp_queued_prompts.empty() && active_passive->passive_queued_prompt_archive);
	UAM_ASSERT_EQ(nlohmann::json::parse(active_passive->passive_queued_prompt_archive->canonical_prompts_json), retained_archive);

	// Policy after the fixed probe ceiling is unknown, not active admission.
	const auto capped_root = temp.root / "capped";
	ChatSession capped;
	capped.id = "unproven-active-policy";
	UAM_ASSERT(ChatRepository::SaveChat(capped_root, capped));
	const auto capped_primary = AppPaths::UamChatFilePath(capped_root, capped.id);
	auto delayed_policy = nlohmann::json::parse(ReadFile(capped_primary));
	delayed_policy["a_inert_padding"] = std::string(64U * 1024U, 'p');
	UAM_ASSERT(uam::io::WriteTextFile(capped_primary, delayed_policy.dump()));
	const auto capped_before = ReadFile(capped_primary);
	capped.imported_read_only = true;
	UAM_ASSERT(!ChatRepository::SaveChat(capped_root, capped));
	UAM_ASSERT_EQ(ReadFile(capped_primary), capped_before);
}

UAM_TEST(LocalChatBundleNonemptyActiveQueueKeepsExistingConversionReadCeiling)
{
	TempDir temp("uam-bundle-nonempty-active-policy-ceiling");
	ChatSession active;
	active.id = "nonempty-active-conversion-ceiling";
	uam::AcpQueuedUserPromptState prompt;
	prompt.id = "large-authored-queue";
	prompt.text = std::string(128U * 1024U, 'q');
	active.acp_queued_prompts.push_back(prompt);
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, active));
	const auto primary = AppPaths::UamChatFilePath(temp.root, active.id);
	UAM_ASSERT(!fs::exists(uam::chat_pages::IndexPath(primary)));
	const auto archive = nlohmann::json::parse(ReadFile(primary)).at("acp_queued_prompts");
	active.imported_read_only = true;
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, active));
	UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(primary)).at("acp_queued_prompts"), archive);
	const auto passive = ChatRepository::LoadLocalChat(temp.root, active.id);
	UAM_ASSERT(passive && passive->imported_read_only && passive->passive_queued_prompt_archive);
	UAM_ASSERT(passive->acp_queued_prompts.empty());
	UAM_ASSERT_EQ(nlohmann::json::parse(passive->passive_queued_prompt_archive->canonical_prompts_json), archive);
}
#endif

namespace
{
	// Field set written by v4.9.0 ChatRepository::SaveChatImpl for an ordinary local chat.
	nlohmann::json V49ChatDocument(const std::string& id, const std::string& title, const std::string& folder_id)
	{
		return {
		    {"id", id}, {"execution_host_id", "local"}, {"provider_id", "codex-cli"}, {"native_session_id", ""},
		    {"remote_turn_reconnect_pending", false}, {"remote_process_exists", false}, {"remote_stop_cleanup_pending", false},
		    {"remote_restart_pending", false}, {"remote_process_control_token", ""}, {"remote_delivered_stdout_cursor", 0},
		    {"remote_delivered_stderr_cursor", 0}, {"remote_source_exit_pending", false}, {"remote_source_exit_code", 0},
		    {"remote_uam_control_channel_id", ""}, {"remote_interaction_responses", nlohmann::json::array()},
		    {"remote_prompt_delivery_id", ""}, {"remote_prompt_delivery_payload", ""}, {"remote_prompt_delivery_session_id", ""},
		    {"remote_active_turn_id", ""}, {"remote_turn_serial", 0}, {"remote_turn_user_message_index", -1},
		    {"remote_next_request_id", 1}, {"remote_pending_requests", nlohmann::json::array()},
		    {"acp_queued_prompts", nlohmann::json::array()}, {"acp_dispatched_queued_prompt_count", 0},
		    {"parent_chat_id", ""}, {"branch_root_chat_id", ""}, {"branch_from_message_index", -1},
		    {"branch_message_edited", false}, {"branch_operation_id", ""}, {"branch_retry_error", ""},
		    {"folder_id", folder_id}, {"title", title}, {"created_at", "2026-06-01 10:00:00"},
		    {"updated_at", "2026-06-02 11:00:00"}, {"last_opened_at", "2026-06-02 11:00:00"}, {"pinned", true},
		    {"linked_files", nlohmann::json::array()}, {"workspace_directory", ""}, {"workspace_isolation_kind", ""},
		    {"workspace_source_directory", ""}, {"workspace_base_ref", ""}, {"workspace_branch_name", ""},
		    {"workspace_worktree_directory", ""}, {"imported_read_only", false}, {"approval_mode", "default"},
		    {"uam_agent_id", "build"}, {"last_prompt_agent_definition_hash", ""}, {"agent_run_id", ""},
		    {"goal_owner_chat_id", ""}, {"goal_iteration_goal_id", ""}, {"goal_iteration_turn_kind", ""},
		    {"goal_iteration_repair_attempts", 0}, {"commandSafetyTier", "standard"}, {"computer_use_backend", "auto"},
		    {"model_id", ""}, {"reviewer_model_id", ""}, {"reasoning_effort", ""}, {"service_tier", ""},
		    {"service_tier_explicit", false}, {"extra_flags", ""}, {"memory_level", "off"}, {"memory_enabled", false},
		    {"memory_last_processed_message_count", 0}, {"memory_last_processed_at", ""}, {"small_model_mode", false},
		    {"uamControlEnabled", false},
		    {"messages", nlohmann::json::array({
		        {{"role", "user"}, {"content", "Old question"}, {"created_at", "2026-06-01 10:00:00"}},
		        {{"role", "assistant"}, {"content", "Old answer"}, {"created_at", "2026-06-01 10:00:05"}, {"provider", "codex-cli"}},
		    })},
		};
	}

	// Minimal v4.9.0 data root: settings.txt, folders.txt and chats/<id>.json.
	fs::path WriteV49DataRoot(const fs::path& root)
	{
		fs::create_directories(AppPaths::UamChatsRootPath(root));
		UAM_ASSERT(uam::io::WriteTextFile(root / "settings.txt", "active_provider_id=codex-cli\n"));
		UAM_ASSERT(uam::io::WriteTextFile(root / "folders.txt",
		    "folders_format_version=1\n\n[folder]\nid=legacy-folder\ntitle=Old work\ndirectory=\ncollapsed=0\nexecution_host_id=local\n\nfolders_complete=1\n"));
		UAM_ASSERT(uam::io::WriteTextFile(AppPaths::UamChatFilePath(root, "legacy-chat-a"), V49ChatDocument("legacy-chat-a", "Old chat A", "legacy-folder").dump(2)));
		UAM_ASSERT(uam::io::WriteTextFile(AppPaths::UamChatFilePath(root, "legacy-chat-b"), V49ChatDocument("legacy-chat-b", "Old chat B", "").dump(2)));
		return root;
	}

	std::map<std::string, std::string> TreeBytes(const fs::path& root)
	{
		std::map<std::string, std::string> bytes;
		for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root))
			if (entry.is_regular_file()) bytes[fs::relative(entry.path(), root).generic_string()] = ReadFile(entry.path());
		return bytes;
	}
}

UAM_TEST(ImportedChatsKeepTheirMemoryLevelOrFollowTheSettings)
{
	TempDir temp("uam-import-memory-level");
	const fs::path legacy = WriteV49DataRoot(temp.root / "legacy");
	// The first chat was saved before chats had a memory level, and only mentions one in its text; the second was Off.
	nlohmann::json document = V49ChatDocument("legacy-chat-a", "Old chat A", "legacy-folder");
	document.erase("memory_level");
	document["memory_enabled"] = true;
	document["messages"][0]["content"] = "What does \"memory_level\": \"open\" do?";
	UAM_ASSERT(uam::io::WriteTextFile(AppPaths::UamChatFilePath(legacy, "legacy-chat-a"), document.dump(2)));
	const auto level = [](const fs::path& root, const std::string& id) { return ChatRepository::LoadLocalChat(root, id)->memory_level; };

	const fs::path bundle = temp.root / "bundle";
	UAM_ASSERT(uam::LocalChatBundleService::Export(legacy, bundle).ok);
	const fs::path copied = temp.root / "copied";
	UAM_ASSERT(uam::LocalChatBundleService::ImportLegacyDataRoot(copied, legacy).ok);
	UAM_ASSERT_EQ(level(copied, "legacy-chat-a"), std::string("default"));
	UAM_ASSERT_EQ(level(copied, "legacy-chat-b"), std::string("off"));

	const fs::path shared = temp.root / "shared";
	UAM_ASSERT(uam::LocalChatBundleService::Import(shared, bundle).ok);
	UAM_ASSERT_EQ(level(shared, "legacy-chat-a"), std::string("default"));
	UAM_ASSERT_EQ(level(shared, "legacy-chat-b"), std::string("off"));
}

UAM_TEST(LegacyDataRootImportCopiesV49ChatsOnceWithoutTouchingSource)
{
	TempDir temp("uam-legacy-data-root");
	const fs::path legacy = WriteV49DataRoot(temp.root / "old-exe" / "data");
	const fs::path target = temp.root / "target";
	ChatSession existing;
	existing.id = "legacy-chat-b";
	existing.provider_id = "codex-cli";
	existing.title = "Already here";
	existing.messages.push_back(Message{MessageRole::User, "Keep me"});
	UAM_ASSERT(ChatRepository::SaveChat(target, existing));
	const std::map<std::string, std::string> source_before = TreeBytes(legacy);
	UAM_ASSERT(uam::LocalChatBundleService::LegacyDataRootPending(target, legacy));
	UAM_ASSERT(!uam::LocalChatBundleService::LegacyDataRootPending(target, target));

	const uam::LocalChatBundleImportResult first = uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy);
	UAM_ASSERT(first.ok);
	UAM_ASSERT(!uam::LocalChatBundleService::LegacyDataRootPending(target, legacy));
	UAM_ASSERT_EQ(first.total_count, std::size_t{2});
	UAM_ASSERT_EQ(first.imported_count, std::size_t{1});
	UAM_ASSERT_EQ(first.imported_folders.size(), std::size_t{1});
	UAM_ASSERT_EQ(TreeBytes(legacy), source_before);

	const std::vector<ChatSession> chats = ChatRepository::LoadLocalChatSummaries(target);
	UAM_ASSERT_EQ(chats.size(), std::size_t{2});
	const std::optional<ChatSession> imported = ChatRepository::LoadLocalChat(target, "legacy-chat-a");
	UAM_ASSERT(imported.has_value());
	UAM_ASSERT_EQ(imported->title, std::string("Old chat A"));
	UAM_ASSERT_EQ(imported->folder_id, std::string("legacy-folder"));
	UAM_ASSERT(imported->pinned);
	UAM_ASSERT_EQ(imported->messages.size(), std::size_t{2});
	UAM_ASSERT_EQ(imported->messages[1].content, std::string("Old answer"));
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(target, "legacy-chat-b")->title, std::string("Already here"));
	const std::vector<ChatFolder> folders = ChatFolderStore::Load(target);
	UAM_ASSERT_EQ(folders.size(), std::size_t{1});
	UAM_ASSERT_EQ(folders[0].id, std::string("legacy-folder"));

	// Once complete, the source is never imported again, even after the user deletes its chats.
	std::error_code ec;
	fs::remove(AppPaths::UamChatFilePath(target, "legacy-chat-a"), ec);
	fs::remove(AppPaths::UamChatSummaryFilePath(target, "legacy-chat-a"), ec);
	const uam::LocalChatBundleImportResult second = uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy);
	UAM_ASSERT(second.ok);
	UAM_ASSERT_EQ(second.imported_count, std::size_t{0});
	UAM_ASSERT(!ChatRepository::LoadLocalChat(target, "legacy-chat-a").has_value());
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChatSummaries(target).size(), std::size_t{1});
	UAM_ASSERT_EQ(TreeBytes(legacy), source_before);
}

#if defined(__APPLE__) || defined(_WIN32)
namespace
{
	/// An earlier data root whose chat refers to an original in its transcript, one in its queue and a thumbnail.
	ChatSession WriteLegacyRootWithSavedFiles(const fs::path& root)
	{
		ChatSession chat = SaveBundleNativeOriginals(root);
		MessageAttachment picture;
		picture.id = "picture";
		picture.name = "picture.png";
		picture.kind = "image";
		picture.mime_type = "image/png";
		picture.path = uam::paths::Utf8PathString(root / "picture.png");
		picture.size_bytes = 4;
		picture.preview_key = uam::attachment_preview::Digest("thumbnail bytes");
		UAM_ASSERT(uam::io::WriteTextFile(root / "attachment-previews" / (picture.preview_key + ".png"), "thumbnail bytes"));
		Message message{MessageRole::User, "See this picture"};
		message.attachments.push_back(picture);
		chat.messages.push_back(std::move(message));
		UAM_ASSERT(ChatRepository::SaveChat(root, chat));
		return *ChatRepository::LoadLocalChat(root, chat.id);
	}

	bool HasSavedFiles(const fs::path& root, const ChatSession& chat)
	{
		return bundle_assets::ReadOwned(root, chat.id, chat.messages[0].attachments[0].native_asset_key).ok &&
		    bundle_assets::ReadOwned(root, chat.id, chat.acp_queued_prompts[0].attachments[0].native_asset_key).ok &&
		    fs::exists(root / "attachment-previews" / (chat.messages[1].attachments[0].preview_key + ".png"));
	}
}

UAM_TEST(LegacyDataRootImportCopiesSavedOriginalsAndThumbnails)
{
	TempDir temp("uam-legacy-originals");
	const fs::path legacy = temp.root / "legacy", target = temp.root / "target";
	const ChatSession chat = WriteLegacyRootWithSavedFiles(legacy);
	const auto source_before = BundleFileSnapshot(legacy);

	const uam::LocalChatBundleImportResult result = uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy);
	UAM_ASSERT(result.ok && result.imported_count == 1 && result.errors.empty());
	UAM_ASSERT(HasSavedFiles(target, chat));
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(target, chat.id)->messages, chat.messages);
	UAM_ASSERT_EQ(BundleFileSnapshot(legacy), source_before);
	// One chat without its originals used to stop every export.
	UAM_ASSERT(uam::LocalChatBundleService::Export(target, temp.root / "bundle").ok);
}

UAM_TEST(LegacyDataRootImportIsOfferedAgainUntilEveryOriginalIsCopied)
{
	TempDir temp("uam-legacy-originals-retry");
	const fs::path legacy = temp.root / "legacy", target = temp.root / "target";
	const ChatSession chat = WriteLegacyRootWithSavedFiles(legacy);
	const fs::path original = FindBundleOriginalFile(legacy, BundlePngBytes());
	fs::rename(original, temp.root / "moved-away");

	const uam::LocalChatBundleImportResult first = uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy);
	UAM_ASSERT(!first.ok && first.degraded && first.errors.size() == 1);
	UAM_ASSERT(uam::strings::Contains(first.errors.front(), "Choose Copy chats to try again")); // The prompt's button says Copy chats.
	UAM_ASSERT(ChatRepository::LoadLocalChat(target, chat.id).has_value());
	UAM_ASSERT(uam::LocalChatBundleService::LegacyDataRootPending(target, legacy));

	fs::rename(temp.root / "moved-away", original);
	const uam::LocalChatBundleImportResult second = uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy);
	UAM_ASSERT(second.ok && second.imported_count == 0);
	UAM_ASSERT(HasSavedFiles(target, chat));
	UAM_ASSERT(!uam::LocalChatBundleService::LegacyDataRootPending(target, legacy));
}

UAM_TEST(ChatsCopiedWithoutTheirFilesByAnEarlierReleaseGetThemBackOnce)
{
	TempDir temp("uam-legacy-originals-repair");
	const fs::path legacy = temp.root / "legacy", target = temp.root / "target";
	const ChatSession chat = WriteLegacyRootWithSavedFiles(legacy);
	UAM_ASSERT(uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy).ok);
	const fs::path originals = target / std::string(bundle_assets::kStoreDirectory);
	const fs::path ledger_path = target / "legacy-data-imports.json";
	const auto forget_files = [&]
	{
		fs::remove_all(originals);
		fs::remove_all(target / "attachment-previews");
	};
	// The records an earlier release wrote, and an original cut short by an interrupted copy.
	forget_files();
	nlohmann::json ledger = nlohmann::json::parse(ReadFile(ledger_path));
	ledger.erase("chat_files_pending");
	UAM_ASSERT(uam::io::WriteTextFile(ledger_path, ledger.dump()));
	const fs::path original = FindBundleOriginalFile(legacy, BundlePngBytes());
	const fs::path generation = originals / original.parent_path().parent_path().filename() / original.parent_path().filename();
	fs::create_directories(generation);
#if !defined(_WIN32)
	for (const fs::path& directory : {originals, generation.parent_path(), generation}) fs::permissions(directory, fs::perms::owner_all);
#endif
	UAM_ASSERT(uam::io::WriteTextFile(generation / original.filename(), "cut short"));

	fs::rename(legacy, temp.root / "unplugged");
	uam::LocalChatBundleService::CopyMissingLegacyChatFiles(target);
	fs::rename(temp.root / "unplugged", legacy);
	UAM_ASSERT(!HasSavedFiles(target, chat));
	uam::LocalChatBundleService::CopyMissingLegacyChatFiles(target);
	UAM_ASSERT(HasSavedFiles(target, chat));
	UAM_ASSERT(uam::LocalChatBundleService::Export(target, temp.root / "bundle").ok);

	forget_files();
	uam::LocalChatBundleService::CopyMissingLegacyChatFiles(target);
	UAM_ASSERT(!fs::exists(originals)); // A finished source is not read again.
}
#endif

UAM_TEST(LegacyDataRootImportCopiesNoChatsWhenItsWorkspacesCannotBeSaved)
{
	TempDir temp("uam-legacy-data-root-folders-first");
	const fs::path legacy = WriteV49DataRoot(temp.root / "legacy");
	const fs::path target = temp.root / "target";
	// Non-empty directories where folders.txt and its backup belong make only the folder save fail.
	const fs::path folders_path = target / "folders.txt";
	const fs::path folders_backup_path = uam::io::MakeBackupPath(folders_path);
	fs::create_directories(folders_path);
	fs::create_directories(folders_backup_path);
	UAM_ASSERT(uam::io::WriteTextFile(folders_path / "block", "block"));
	UAM_ASSERT(uam::io::WriteTextFile(folders_backup_path / "block", "block"));

	const uam::LocalChatBundleImportResult blocked = uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy);
	UAM_ASSERT(!blocked.ok);
	UAM_ASSERT_EQ(blocked.imported_count, std::size_t{0});
	UAM_ASSERT(blocked.imported_folders.empty());
	// A copied chat would have named a workspace this root never saved.
	UAM_ASSERT(!ChatRepository::LoadLocalChat(target, "legacy-chat-a").has_value());
	UAM_ASSERT(uam::LocalChatBundleService::LegacyDataRootPending(target, legacy));

	fs::remove_all(folders_path);
	fs::remove_all(folders_backup_path);
	const uam::LocalChatBundleImportResult retried = uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy);
	UAM_ASSERT(retried.ok);
	const std::optional<ChatSession> imported = ChatRepository::LoadLocalChat(target, "legacy-chat-a");
	UAM_ASSERT(imported.has_value());
	const std::vector<ChatFolder> folders = ChatFolderStore::Load(target);
	UAM_ASSERT_EQ(folders.size(), std::size_t{1});
	UAM_ASSERT_EQ(imported->folder_id, folders[0].id);
}

UAM_TEST(LegacyDataRootImportRetriesWhenAChatCannotBeRead)
{
	TempDir temp("uam-legacy-data-root-retry");
	const fs::path legacy = WriteV49DataRoot(temp.root / "legacy");
	const fs::path target = temp.root / "target";
	UAM_ASSERT(uam::io::WriteTextFile(AppPaths::UamChatFilePath(legacy, "legacy-chat-broken"), "{not json"));

	const uam::LocalChatBundleImportResult first = uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy);
	UAM_ASSERT(!first.ok);
	UAM_ASSERT_EQ(first.imported_count, std::size_t{2});
	UAM_ASSERT_EQ(first.failed_count, std::size_t{1});

	// A chat deleted between attempts stays deleted when the source is retried.
	std::error_code ec;
	fs::remove(AppPaths::UamChatFilePath(target, "legacy-chat-a"), ec);
	fs::remove(AppPaths::UamChatSummaryFilePath(target, "legacy-chat-a"), ec);
	UAM_ASSERT(uam::io::WriteTextFile(AppPaths::UamChatFilePath(legacy, "legacy-chat-broken"), V49ChatDocument("legacy-chat-broken", "Fixed", "").dump()));
	const uam::LocalChatBundleImportResult second = uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy);
	UAM_ASSERT(second.ok);
	UAM_ASSERT_EQ(second.imported_count, std::size_t{1});
	UAM_ASSERT(!ChatRepository::LoadLocalChat(target, "legacy-chat-a").has_value());
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChatSummaries(target).size(), std::size_t{2});
}

UAM_TEST(LegacyDataRootImportKeepsDeletedNativeSessionsDeleted)
{
	TempDir temp("uam-legacy-data-root-tombstone");
	const fs::path legacy = WriteV49DataRoot(temp.root / "legacy");
	const fs::path target = temp.root / "target";
	fs::create_directories(target);
	nlohmann::json deleted = V49ChatDocument("legacy-chat-native", "Deleted here", "");
	// Codex keeps only canonical thread IDs; no workspace exercises the provider||session key.
	deleted["native_session_id"] = "0199a1b2-c3d4-7e5f-8a9b-0c1d2e3f4a5b";
	UAM_ASSERT(uam::io::WriteTextFile(AppPaths::UamChatFilePath(legacy, "legacy-chat-native"), deleted.dump()));
	const std::optional<ChatSession> deleted_chat = ChatRepository::LoadLocalChat(legacy, "legacy-chat-native");
	UAM_ASSERT(deleted_chat.has_value());
	std::vector<std::string> added;
	UAM_ASSERT(ChatHistorySyncService().AddNativeImportTombstones(target, {*deleted_chat}, added));
	UAM_ASSERT_EQ(added.size(), std::size_t{1});

	const uam::LocalChatBundleImportResult result = uam::LocalChatBundleService::ImportLegacyDataRoot(target, legacy);
	UAM_ASSERT(result.ok);
	UAM_ASSERT_EQ(result.imported_count, std::size_t{2});
	UAM_ASSERT(!ChatRepository::LoadLocalChat(target, "legacy-chat-native").has_value());
}

UAM_TEST(LegacyDataRootBrandNewStopsAskingWithoutCopying)
{
	TempDir temp("uam-legacy-data-root-brand-new");
	const fs::path legacy = WriteV49DataRoot(temp.root / "legacy");
	const fs::path target = temp.root / "target";
	fs::create_directories(target);
	const std::map<std::string, std::string> source_before = TreeBytes(legacy);
	UAM_ASSERT(uam::LocalChatBundleService::LegacyDataRootPending(target, legacy));
	UAM_ASSERT(uam::LocalChatBundleService::DeclineLegacyDataRoot(target, legacy));
	UAM_ASSERT(!uam::LocalChatBundleService::LegacyDataRootPending(target, legacy));
	UAM_ASSERT(ChatRepository::LoadLocalChatSummaries(target).empty());
	UAM_ASSERT(ChatFolderStore::Load(target).empty());
	UAM_ASSERT_EQ(TreeBytes(legacy), source_before);

	// A damaged ledger cannot record any answer, so the prompt is not shown at all.
	const fs::path damaged = temp.root / "damaged";
	fs::create_directories(damaged);
	UAM_ASSERT(uam::io::WriteTextFile(damaged / "legacy-data-imports.json", "{not json"));
	UAM_ASSERT(!uam::LocalChatBundleService::LegacyDataRootPending(damaged, legacy));
}

UAM_TEST(LegacyDataRootDiscoveryFindsDefaultAppDataAndExecutableRoots)
{
	TempDir temp("uam-legacy-data-root-discovery");
	const fs::path local_default = WriteV49DataRoot(temp.root / "Local" / "Universal Agent Manager");
	const fs::path roaming = WriteV49DataRoot(temp.root / "Roaming" / "Universal Agent Manager");
	const fs::path beside_exe = WriteV49DataRoot(temp.root / "old-exe" / "data");
	const fs::path executable = temp.root / "old-exe" / "universal_agent_manager.exe";
	const fs::path current = temp.root / "chosen-root";
	fs::create_directories(current);
	ScopedEnvVar app_data("APPDATA", uam::paths::Utf8PathString(temp.root / "Roaming"));

	// UAM_DATA_DIR or a chosen folder elsewhere: every earlier root is offered once, in order.
	const std::vector<fs::path> pending = uam::LocalChatBundleService::PendingLegacyDataRoots(current, local_default, executable);
	UAM_ASSERT_EQ(pending.size(), std::size_t{3});
	UAM_ASSERT(pending[0] == local_default);
	UAM_ASSERT(pending[1] == roaming);
	UAM_ASSERT(pending[2] == beside_exe);

	// The default root in use is never offered to itself, and answered roots stop appearing.
	UAM_ASSERT_EQ(uam::LocalChatBundleService::PendingLegacyDataRoots(local_default, local_default, executable).size(), std::size_t{2});
	UAM_ASSERT(uam::LocalChatBundleService::DeclineLegacyDataRoot(current, roaming));
	UAM_ASSERT(uam::LocalChatBundleService::ImportLegacyDataRoot(current, local_default).ok);
	const std::vector<fs::path> remaining = uam::LocalChatBundleService::PendingLegacyDataRoots(current, local_default, executable);
	UAM_ASSERT_EQ(remaining.size(), std::size_t{1});
	UAM_ASSERT(remaining[0] == beside_exe);
}

UAM_TEST(LocalChatBundleExportIncludesQueuedMessagesSavedOnlyBesideTheChat)
{
	TempDir temp("uam-bundle-queue-journal");
	const fs::path source = temp.root / "source", bundle = temp.root / "bundle", target = temp.root / "target";
	ChatSession chat;
	chat.id = "queued-beside-chat";
	chat.provider_id = "codex-cli";
	chat.title = "Queued";
	chat.created_at = chat.updated_at = "2026-10-10T12:00:00Z";
	chat.messages.push_back(Message{MessageRole::User, "Started"});
	UAM_ASSERT(ChatRepository::SaveChat(source, chat));
	chat = *ChatRepository::LoadLocalChat(source, chat.id);
	uam::AcpQueuedUserPromptState prompt;
	prompt.id = "follow-up";
	prompt.text = "Queued after the last full save";
	chat.acp_queued_prompts.push_back(prompt);
	UAM_ASSERT(ChatRepository::SaveQueuedPromptOutbox(source, chat));
	const std::string primary = ReadFile(AppPaths::UamChatFilePath(source, chat.id));
	UAM_ASSERT(primary.find(prompt.text) == std::string::npos);

	const uam::LocalChatBundleExportResult exported = uam::LocalChatBundleService::Export(source, bundle);
	UAM_ASSERT(exported.ok && exported.warnings.empty());
	UAM_ASSERT_EQ(ReadFile(AppPaths::UamChatFilePath(source, chat.id)), primary);
	UAM_ASSERT(uam::LocalChatBundleService::Import(target, bundle).ok);
	const auto archive = ChatRepository::ParseArchivalQueuedPrompts(ReadFile(AppPaths::UamChatFilePath(target, chat.id)), chat.id);
	UAM_ASSERT(archive && archive->size() == 1);
	UAM_ASSERT_EQ(archive->front().text, prompt.text);

	// An unreadable queue file cannot be exported, so the export says so instead of dropping it silently.
	UAM_ASSERT(uam::io::WriteTextFile(source / "queue-outboxes" / (chat.id + ".json"), "{damaged"));
	const uam::LocalChatBundleExportResult uncertain = uam::LocalChatBundleService::Export(source, temp.root / "bundle-2");
	UAM_ASSERT(uncertain.ok);
	UAM_ASSERT_EQ(uncertain.warnings.size(), std::size_t{1});
}
