#pragma once

#include "common/state/app_state.h"
#include "common/chat/chat_folder_store.h"
#include "common/chat/chat_repository.h"
#include "common/runtime/terminal/terminal_provider_cli.h"

#include <optional>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace uam { class PreparedBranchOriginals; }

namespace uam
{
	/// <summary>Only the workspace and session needed to protect shared native history.</summary>
	struct NativeDeletionOwner
	{
		std::string workspace_directory;
		std::string native_session_id;
		bool unresolved_session = false;
	};

	struct DeletionRejection
	{
		std::string id;
		std::string error;
	};

	/// <summary>Text facts that decide which provider history kept chats and workspaces own. The UI thread copies them
	/// without touching the disk; a worker resolves their paths.</summary>
	struct DeletionOwnershipFacts
	{
		struct Chat
		{
			std::string provider_id;
			std::string execution_host_id;
			std::string workspace_directory;
			std::string workspace_worktree_directory;
			std::string native_session_id;
			std::string resolved_native_session_id;
			/// <summary>Where a local chat without its own directory runs.</summary>
			std::string default_directory;
			/// <summary>An archived agent chat protects its session, not its workspace.</summary>
			bool session_only = false;
			bool operator==(const Chat&) const = default;
		};
		std::vector<Chat> chats;
		std::vector<ChatFolder> kept_folders;
	};

	/// <summary>A kept chat whose saved file still has to follow its new branch link.</summary>
	struct RelinkedChatSave
	{
		/// <summary>Metadata only; the messages stay the ones in the saved file.</summary>
		ChatSession chat;
		std::string storage_revision;
		/// <summary>The open chat holds its messages, which SupplyRelinkedTranscripts copies if the saved file lacks them.</summary>
		bool transcript_in_memory = false;
	};

	/// <summary>Owned snapshot for background staging and cleanup. Live state is committed on the UI thread.</summary>
	struct WorkspaceDeletionTask
	{
		AppState snapshot;
		std::vector<std::string> folder_ids;
		std::unordered_set<std::string> deleted_ids;
		/// <summary>Finished sub-agents deleted with their root chat, whose saved records are read on the worker.</summary>
		std::unordered_set<std::string> archived_agent_ids;
		std::unordered_set<std::string> retained_native_keys;
		std::unordered_set<std::string> retained_workspace_keys;
		std::vector<NativeDeletionOwner> retained_native_owners;
		DeletionOwnershipFacts ownership;
		/// <summary>True once the record on disk names the owners in ownership.</summary>
		bool ownership_recorded = false;
		bool ownership_failed = false;
		bool tombstones_saved = false;
		std::vector<std::string> added_tombstones;
		std::shared_ptr<PreparedFolderSave> prepared_folders;
		/// <summary>Set by the commit for the worker that writes what the commit changed in memory.</summary>
		std::vector<RelinkedChatSave> relinked_saves;
		std::vector<RevisionedVector<Message>> released_transcripts;
		std::unordered_set<std::string> context_in_use_ids;
		StagedAttachmentReferences kept_attachments;
		std::vector<std::string> commit_failures;
		std::vector<std::string> newer_relinked_saves;
		bool committed = false;
		bool metadata_persisted = false;
		bool outcome_published = false;
		/// <summary>Requested chat families or workspaces refused by their safeguards while the rest proceed.</summary>
		std::vector<DeletionRejection> rejected;
		/// <summary>Worker-only logical item completions; observers must marshal live state to the UI thread.</summary>
		std::function<void(std::size_t, std::size_t, const std::string&)> progress;
		/// <summary>What could not be removed and why, one item per line. Set when a phase fails.</summary>
		std::string failure_detail;
		/// <summary>Continues the deletion already recorded on disk instead of recording a new one.</summary>
		bool resume_pending = false;
		/// <summary>Kept chats whose saved file still names a deleted chat as its parent, found on the worker of another try.</summary>
		std::unordered_set<std::string> relinked_ids;
		bool commit_rejected = false;
		bool deleting_chats = false;
		bool metadata_saved = false;
	};

	/// <summary>Checks live runtime safeguards and captures deletion snapshots on the UI thread. Loaded transcripts of the
	/// deleted chats move into the task; RestoreDeletionTranscripts returns them when the deletion does not commit.</summary>
	bool PrepareWorkspaceDeletion(AppState& app, const std::vector<std::string>& folder_ids, WorkspaceDeletionTask& task);
	/// <summary>Preflights selected chats and captures only their rollback snapshots.</summary>
	bool PrepareChatDeletion(AppState& app, const std::vector<std::string>& chat_ids, WorkspaceDeletionTask& task);
	/// <summary>Multi-selection preflight: admits each branch family separately and records refused families in task.rejected.</summary>
	bool PrepareChatDeletionBatch(AppState& app, const std::vector<std::string>& chat_ids, WorkspaceDeletionTask& task);
	/// <summary>Multi-selection preflight: admits each workspace separately and records refused workspaces in task.rejected.</summary>
	bool PrepareWorkspaceDeletionBatch(AppState& app, const std::vector<std::string>& folder_ids, WorkspaceDeletionTask& task);
	/// <summary>Resolves the captured owners to provider sessions and workspaces on a worker. Reads the disk, writes nothing.</summary>
	void ResolveDeletionOwnership(WorkspaceDeletionTask& task);
	/// <summary>Writes the durable recovery transaction using only owned snapshots on a worker.</summary>
	bool StageWorkspaceDeletion(WorkspaceDeletionTask& task);
	/// <summary>Gives the chats of a deletion that stopped before its commit their loaded transcripts back.</summary>
	void RestoreDeletionTranscripts(AppState& app, WorkspaceDeletionTask& task);
	enum class DeletionCommitStep { RecordOwnership, Committed, Rejected };
	/// <summary>Merges a staged deletion into live state on the UI thread, in memory only. Answers RecordOwnership when the
	/// record on disk does not match the current owners yet: run RecordDeletionOwnership on a worker, then call this again.</summary>
	DeletionCommitStep AdvanceDeletionCommit(AppState& app, WorkspaceDeletionTask& task);
	/// <summary>Resolves the captured owners and writes the final record and tombstones on a worker.</summary>
	bool RecordDeletionOwnership(WorkspaceDeletionTask& task);
	/// <summary>Writes branch links and staged file removals after the commit, on a worker. Cleanup runs it when needed.
	/// False when a kept chat's saved file lacks messages that UAM has in memory: call SupplyRelinkedTranscripts on the UI
	/// thread, then this again.</summary>
	bool PersistCommittedDeletion(WorkspaceDeletionTask& task);
	bool NeedsRelinkedTranscripts(const WorkspaceDeletionTask& task);
	void SupplyRelinkedTranscripts(const AppState& app, WorkspaceDeletionTask& task);
	/// <summary>Runs every commit step on the calling thread.</summary>
	void CommitWorkspaceDeletion(AppState& app, WorkspaceDeletionTask& task);
	/// <summary>Removes committed history on a worker; failures retain the recovery transaction.</summary>
	bool CleanupWorkspaceDeletion(WorkspaceDeletionTask& task);
	/// <summary>Tells the user about a deletion whose cleanup did not finish, or withdraws that once it did.</summary>
	void PublishDeletionOutcome(AppState& app, WorkspaceDeletionTask& task, bool completed);
	/// <summary>Publishes the outcome of a deletion that stopped on the way, for example because its worker could not run. A record
	/// on disk still deletes its chats at the next start, so they stay locked for another try instead of being given back.</summary>
	void SettleStoppedDeletion(AppState& app, WorkspaceDeletionTask& task);
	/// <summary>Captures the unfinished deletion for another try through the ordinary stage, commit and cleanup phases.
	/// False with a status line when it cannot run now, or without a pending deletion when nothing is left to do.</summary>
	bool PreparePendingDeletionRetry(AppState& app, WorkspaceDeletionTask& task);

	/// <summary>Chats and workspaces that the user deleted but UAM has not finished removing from disk.</summary>
	struct PendingDeletionItems
	{
		std::unordered_set<std::string> chat_ids;
		std::unordered_set<std::string> folder_ids;
	};
	/// <summary>Reads the deletion record, so every reader of saved chats can leave deleted items out. Empty without one.</summary>
	PendingDeletionItems ReadPendingDeletionItems(const std::filesystem::path& data_root);
	/// <summary>Leaves the deleted chats out and gives their branches the parent the finished deletion would.</summary>
	void HidePendingDeletionChats(const std::filesystem::path& data_root, std::vector<ChatSession>& chats);
	void HidePendingDeletionFolders(const std::filesystem::path& data_root, std::vector<ChatFolder>& folders);
	/// <summary>The recorded copies of those chats, which still name the provider sessions that must not be imported again.</summary>
	std::vector<ChatSession> ReadPendingDeletionChats(const std::filesystem::path& data_root);
	std::vector<ChatFolder> ReadPendingDeletionFolders(const std::filesystem::path& data_root);

	struct WorkspaceFolderRecoveryChat
	{
		std::string id;
		std::string title;
		std::string directory;
		std::string execution_host_id = "local";
		std::string reason;
	};

	struct WorkspaceFolderRecoveryGroup
	{
		std::string title;
		std::string directory;
		std::string execution_host_id = "local";
		std::string existing_folder_id;
		std::vector<std::string> chat_ids;
	};

	struct WorkspaceFolderRecoveryPreview
	{
		std::vector<WorkspaceFolderRecoveryGroup> groups;
		std::vector<WorkspaceFolderRecoveryChat> missing;
		std::vector<WorkspaceFolderRecoveryChat> unavailable;
		std::vector<WorkspaceFolderRecoveryChat> no_location;
	};

	struct WorkspaceFolderRecoveryResult
	{
		std::size_t organized_chat_count = 0;
		std::size_t created_folder_count = 0;
		std::size_t reused_folder_count = 0;
	};

	enum class ChatProviderSwitchResult
	{
		Changed,
		Unchanged,
		UnsupportedProvider,
		ChatNotFound,
		ActiveRuntime,
		RuntimeStopping,
		SaveFailed,
		QueueHeld,
		UncertainDelivery,
	};

	/// <summary>A refusal always wins. Otherwise an uncertain remote delivery needs allow_uncertain_delivery, the user's explicit choice to risk running that prompt twice.</summary>
	ChatProviderSwitchResult SwitchChatProvider(AppState& app, std::string_view chat_id, std::string_view provider_id, bool allow_uncertain_delivery = false);
	/// <summary>True when a queue hold protects nothing, so a native session reset may release it. The chat's messages must be loaded.</summary>
	bool QueueHoldHasNoInput(const AppState& app, const ChatSession& chat);
	/// <summary>Input the user can clear, or a queue-storage problem: refused whatever the user chooses, or null. The chat's messages must be loaded.</summary>
	const char* ProviderSwitchRefusalReason(const AppState& app, const ChatSession& chat);
	/// <summary>True when queued input still has a Resume, Retry or Remove control the user can reach.</summary>
	bool ProviderSwitchQueueHasClearableInput(const AppState& app, const ChatSession& chat);
	/// <summary>States the user cannot clear, so a switch needs the may-run-twice warning instead of a refusal.
	/// Disconnected and StrandedInput also lift the frontend's active-work lock, which would hide that warning.</summary>
	enum class ProviderSwitchOverride
	{
		None,
		Warn,
		Disconnected,
		StrandedInput,
	};
	ProviderSwitchOverride ProviderSwitchOverrideNeeded(const AppState& app, const ChatSession& chat);
	/// <summary>A remote recovery whose transport is down: it retries indefinitely and Stop refuses it until the host answers.</summary>
	bool AcpRemoteRecoveryIsDisconnected(const AppState& app, const ChatSession& chat);
	/// <summary>A native session reset holds the empty-hold Send and its acknowledgement until a new native ID arrives, so
	/// chat moves and folder directory changes refuse with this reason while held, unsent or uncertain input remains.</summary>
	const char* NativeResetRefusalReason(const AppState& app, const ChatSession& chat);
	bool QueueHoldBlocksNativeReset(const AppState& app, const ChatSession& chat);
	/// <summary>Clears the chat and runtime queue hold after a native-reset save commits, unless a remote delivery is still uncertain.</summary>
	void ReleaseQueueHoldAfterNativeReset(AppState& app, ChatSession& chat);
	struct TemporarySideChatContext
	{
		ChatMessagePage page;
		std::string reference;
	};
	/// <summary>Builds a bounded reference from recent messages without copying full message bodies.</summary>
	std::string BuildTemporarySideChatContext(const std::vector<Message>& messages, std::string* error = nullptr);
	/// <summary>Reads a detached tail page on a worker; the parent remains unhydrated.</summary>
	std::optional<TemporarySideChatContext> PrepareTemporarySideChatContext(const std::filesystem::path& data_root,
	    const ChatSession& parent, const std::function<bool()>& cancelled = {});
	/// <summary>Builds a small candidate on the GUI thread without waiting for storage publication.</summary>
	std::optional<ChatSession> BuildTemporarySideChatCandidate(AppState& app, const std::string& parent_id,
	    const TemporarySideChatContext* prepared = nullptr, bool defer_context = false);
	/// <summary>Adopts a worker-verified durable candidate after current-parent checks, without reading primary JSON.</summary>
	bool AdoptTemporarySideChat(AppState& app, ChatSession candidate, const std::filesystem::path& saved_root,
	    std::string_view saved_revision, const std::shared_ptr<const std::uint8_t>& parent_incarnation,
	    const TemporarySideChatContext* prepared = nullptr);
	/// <summary>Synchronous durability helper; the GUI bridge uses candidate/background-save/adoption instead.</summary>
	bool CreateTemporarySideChat(AppState& app, const std::string& parent_id, std::string* created_id,
	    const TemporarySideChatContext* prepared = nullptr);
	bool RequestTemporarySideChatCleanup(AppState& app, const std::string& chat_id);
	bool PollTemporarySideChatCleanup(AppState& app);
	/// <summary>Splits legacy workspaces whose chats run on different machines. Saves the folder list before the chats that
	/// move, so an interruption between the two writes never leaves a saved chat naming an unsaved workspace.
	/// The hook runs between those writes so tests can inspect the files an interruption would leave.</summary>
	bool MigrateWorkspaceFolderOwnership(AppState& app, const std::function<void()>& between_saves_for_tests = {});
	/// <summary>Finishes a deletion an earlier run left behind. False means something is still pending: app.pending_deletion
	/// names it, its record is kept for the next try, and UAM starts normally without the deleted items.</summary>
	bool RecoverPendingDeletionTransaction(AppState& app);
	bool BranchFromMessageAndRetry(AppState& app, const std::string& source_chat_id, int message_index, const std::optional<std::string>& replacement_content, std::string* branch_id_out = nullptr, std::string* error_out = nullptr, const std::optional<std::string>& operation_id = std::nullopt, std::string* warning_out = nullptr, const std::optional<std::vector<std::string>>& retained_attachment_ids = std::nullopt, const ChatSession* prepared_source = nullptr, const ChatSession* prepared_existing_branch = nullptr, uam::PreparedBranchOriginals* prepared_originals = nullptr, const std::optional<std::vector<std::string>>& retained_markdown_store_files = std::nullopt, bool select_chat = true, bool regenerate = true);
	/// Companion callers retain their explicit selection/regeneration controls.
	bool BranchFromMessageAndRetry(AppState& app, const std::string& source_chat_id, int message_index, const std::optional<std::string>& replacement_content, std::string* branch_id_out, std::string* error_out, const std::optional<std::string>& operation_id, std::string* warning_out, const std::optional<std::vector<std::string>>& retained_attachment_ids, const ChatSession* prepared_source, const ChatSession* prepared_existing_branch, bool select_chat, bool regenerate = true);
	WorkspaceFolderRecoveryPreview PreviewUnsortedWorkspaceFolders(const AppState& app);
	/// <summary>Same save order and test hook as MigrateWorkspaceFolderOwnership: folders first, then the chats that move.</summary>
	bool RebuildUnsortedWorkspaceFolders(AppState& app, WorkspaceFolderRecoveryResult* result_out = nullptr,
	    const std::function<void()>& between_saves_for_tests = {});
	/// <summary>Writes one diagnostic line naming the workspace folder IDs that saved chats reference but no saved
	/// workspace has, with a chat count per ID and no paths. Those chats show under Unsorted. Returns the chat count.</summary>
	std::size_t LogDanglingWorkspaceFolderReferences(const AppState& app);
}

bool RemoveChatById(uam::AppState& app, const std::string& chat_id);
bool RemoveChatsByIds(uam::AppState& app, const std::vector<std::string>& chat_ids);
bool DeleteFolderById(uam::AppState& app, const std::string& folder_id);
/// <summary>Preflights all selected workspaces and deletes them in one recoverable transaction.</summary>
bool DeleteFoldersByIds(uam::AppState& app, const std::vector<std::string>& folder_ids);
bool CreateFolder(uam::AppState& app, const std::string& title, const std::string& directory,
                  std::string* created_folder_id = nullptr,
                  const std::string& execution_host_id = "local");
bool RenameFolderById(uam::AppState& app, const std::string& folder_id, const std::string& title, const std::string& directory);
std::string ResolveRequestedNewChatFolderId(uam::AppState& app, const std::string& requested_folder_id = std::string());
