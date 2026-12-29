#pragma once

#include "common/config/vcs_workspace_choices.h"
#include "common/state/app_state.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace uam
{
	/// <summary>Reports disabled snapshots only for known ordinary local folders, preserving Git and unsafe-path validation.</summary>
	std::string ManagedSnapshotDisabledReason(const AppState& app, const ChatSession& chat);
	/// <summary>Refuses original-workspace fallback while prior snapshot ownership is unresolved.</summary>
	std::string ManagedSnapshotBypassError(const AppState& app, const ChatSession& chat);
	/// <summary>
	/// A plain folder with Git repositories directly inside it. A snapshot would drop their history and remotes and copy
	/// every one of them, so an automatic launch works in the original folder. Reads the disk: keep it off per-poll paths.
	/// </summary>
	bool PlainFolderHoldsGitRepositories(const AppState& app, const ChatSession& chat);
	void CancelGitPortRequest(AppState& app, const std::string& chat_id);
	void PollGitPortRequests(AppState& app);
	/// Settles only this request's acknowledged workspace fields, including after query withdrawal.
	bool SettleGitWorktreeCleanupRequest(AppState& app, const std::string& chat_id,
	    const std::shared_ptr<AppState::GitPortRequest>& request);

	/// SVN's ignore rules tell `build` from `Build`. Git does not on a disk that ignores case, the usual one on macOS and Windows,
	/// so in UAM's copy of an SVN working copy it would leave out a new `Build` without a word. Records what only Git ignores as
	/// exceptions to the copy's rules, for UAM and for the agent's own Git; does nothing for any other folder. Call it before
	/// new files are looked for. False, with the reason, when they could not be checked.
	bool ShowNewFilesOnlyGitIgnores(const std::filesystem::path& worktree, std::string* error_out, std::stop_token stop = {});

	enum class GitWorktreeCleanupStage { BeforeWorktreeRemoval, AfterWorktreeRemoval, AfterBranchRemoval, AfterMetadataPublication };

	struct GitChatBranch
	{
		std::string name;
		bool current = false;
	};

	namespace remote { class RunnerClient; }

	/// Which system an SSH folder follows. The roots are the nearest folders holding each system's files, or empty.
	struct RemoteVcsDecision
	{
		vcs_choice::Follow follow = vcs_choice::Follow::NoConflict;
		std::string git_root;
		std::string svn_root;
		std::string git_path;
		std::string svn_path;
	};

	/// The one rule for SSH folders, shared by launch, status, changes and baselines. It reads only the folders' markers, so
	/// it needs no Git or SVN client on the host. `directory` is absolute; false with `error` when the host could not say.
	bool DecideRemoteVcs(remote::RunnerClient& client, const ExecutionHost& host, const AppSettings& settings, const std::string& directory,
	    RemoteVcsDecision& decision, std::string& error, std::stop_token stop = {});

	/// The system followed now for roots DecideRemoteVcs already read, without asking the host again.
	vcs_choice::Follow FollowedRemoteSystem(const ExecutionHost& host, const AppSettings& settings, const RemoteVcsDecision& decision);

	struct GitWorktreeStatus
	{
		bool is_git_repository = false;
		bool is_svn_workspace = false;
		bool managed_repository = false;
		bool isolated = false;
		bool source_dirty = false;
		bool worktree_dirty = false;
		bool worktree_missing = false;
		std::string source_directory;
		std::string worktree_directory;
		std::string branch_name;
		std::string base_ref;
		std::string warning;
		std::string error;
	};

	struct GitWorktreeOperationResult
	{
		bool ok = false;
		GitWorktreeStatus status;
		std::filesystem::path patch_path;
		std::filesystem::path operation_receipt;
		std::string port_state;
		std::string message;
		/// Merge or squash was requested for a UAM-owned local snapshot, which ports back only as a patch. Nothing was changed.
		bool requires_patch_port = false;
		/// The commit a branch should start from no longer exists. Nothing was changed.
		bool base_unavailable = false;
	};

	enum class LocalSnapshotSourceKind { None, Svn, Folder };

	/// <summary>For a local chat isolated in a UAM-owned snapshot (a managed repository exists for it), what it was copied
	/// from: an SVN working copy, or a folder (plain or an unborn Git repository). The same classification snapshot creation
	/// uses, so the commit panel and SVN routing agree with it. A few file-system checks and no subprocess.</summary>
	LocalSnapshotSourceKind DescribeLocalSnapshotSource(const AppState& app, const ChatSession& chat, std::filesystem::path* source_out = nullptr);

	/// <summary>One-line notice added to a patch port that ran in place of the configured merge or squash.</summary>
	inline constexpr std::string_view kSnapshotPatchPortNotice = "Local snapshots port back as a patch; the Merge and Squash port methods apply only to Git worktrees.";

	struct GitTurnCheckpointResult
	{
		bool ok = false;
		bool changed = false;
		std::string checkpoint_sha;
		std::string parent_sha;
		/// What rolling back changes, as `git diff --numstat` prints it: a row of added lines, removed lines and path per file.
		std::string diff;
		std::string message;
		/// Commits made during the turn by the agent or the user, newest first, each as "<short id> <subject>".
		std::vector<std::string> commits;
		/// How many there are; `commits` names at most the newest 50.
		std::size_t commit_count = 0;
		/// Whether undoing everything returns the worktree to where the turn started. False when UAM did not record that, or
		/// when the turn rewrote history or changed branch: then only the changes it left uncommitted can be rolled back.
		bool reaches_turn_start = false;
		/// Why undoing those commits is not offered; empty when it is.
		std::string undo_commits_blocked;
		/// What rolling back changes when those commits are kept; empty when the turn left nothing else.
		std::string diff_keeping_commits;
		/// After a rollback: the commit the worktree went back to.
		std::string head_sha;
	};

	/// A plain-folder snapshot being deleted is first renamed to `<bucket>/<prefix><id hash>`; retention finishes any it finds.
	inline constexpr std::string_view kManagedSnapshotTombstonePrefix = "removing-managed-repository-";

	/// Likewise a managed worktree retention is deleting, renamed to `<bucket>/<prefix><digits>`.
	inline constexpr std::string_view kWorktreeTombstonePrefix = "removing-worktree-";
	bool IsWorktreeTombstoneName(std::string_view name);
	/// Drops the renamed worktree's Git record and deletes its files; false when some are left for a later try.
	bool FinishWorktreeTombstone(const std::filesystem::path& tombstone, std::stop_token stop_token = {});

	/// Puts back a worktree that was being checked for removal when UAM stopped. False when `folder` is not such a folder.
	/// `make_room` moves aside what something else created at its place, for when no chat can be working there yet.
	bool ReturnCheckedWorktree(const std::filesystem::path& folder, bool make_room = false);
	/// The same for every such folder, at startup and whatever the cleanup settings are.
	void ReturnCheckedWorktrees(const std::filesystem::path& data_root);

	struct GitWorktreeRetentionCandidate
	{
		std::filesystem::path directory;
		std::filesystem::path administrative_directory;
		std::string branch_name;
		std::string head_sha;
		std::filesystem::file_time_type activity_at;
	};

	/// What an unused worktree still holds that removing it would lose, for the question Automatic cleanup asks.
	struct GitWorktreeUnsavedWork
	{
		/// The first few changed and new files, and how many there are.
		std::vector<std::string> changed;
		std::size_t changed_count = 0;
		/// Likewise for ignored files and folders.
		std::vector<std::string> ignored;
		std::size_t ignored_count = 0;
		/// Commits that no other branch and no remote holds.
		std::size_t commits = 0;
		/// Initialised submodules, whose own files are not looked through completely.
		bool submodules = false;
		/// Differs once any of this, or a named file's size or time, has changed: an answer counts only for the state it was given for.
		std::string state;
		bool Any() const { return changed_count != 0 || ignored_count != 0 || commits != 0; }
	};

	/// Names one worktree folder the same way whether it exists or not, and whichever link leads to it.
	std::string WorktreeFolderKey(const std::filesystem::path& worktree);

	/// The changed files of a worktree whose folder was removed, kept in `worktrees/saved/<id>` until they are put back.
	struct SavedWorktreeChanges
	{
		std::string id;
		std::filesystem::path folder;
		std::filesystem::path worktree;
		std::filesystem::path repository;
		std::string branch_name;
		std::string head_sha;
		std::string files_tree;
		std::string staged_tree;
		std::string saved_at;
		/// Names the worktree it was saved from, in case another one has stood in the same folder.
		std::string worktree_token;
		std::vector<std::string> files;
		std::size_t file_count = 0;
	};
	std::vector<SavedWorktreeChanges> ListSavedWorktreeChanges(const std::filesystem::path& data_root);
	/// The saved changes that stand in for the missing worktree this chat works in, its own or its parent chat's; empty while that worktree exists.
	std::optional<SavedWorktreeChanges> SavedChangesInPlaceOfWorktree(const std::filesystem::path& data_root, const ChatSession& chat);
	/// Deletes the saved copy and the ref that keeps its commit.
	bool RemoveSavedWorktreeChanges(const SavedWorktreeChanges& saved);
	/// Deletes what a save, a restore or the removal of a copy left behind when it was interrupted more than a day ago. Never a finished copy.
	void RemoveAbandonedSavedWorktreeWork(const std::filesystem::path& data_root, std::stop_token stop_token = {});
	inline constexpr std::string_view kWorktreeReducedMessage = "This chat's worktree folder was removed and only its changed files were kept. Choose Restore worktree in the chat to put it back first.";

	struct GitTurnRollbackSnapshot
	{
		std::string chat_id;
		std::string native_identity_key;
		std::string provider_id;
		std::string execution_host_id;
		std::string workspace_directory;
		std::string workspace_isolation_kind;
		std::string workspace_source_directory;
		std::string workspace_base_ref;
		std::string workspace_branch_name;
		std::string workspace_worktree_directory;
		std::string updated_at;
		std::string persisted_messages_digest;
		std::size_t message_count = 0;
		int message_index = -1;
		std::string checkpoint_sha;
		std::string checkpoint_parent_sha;
	};

	GitTurnRollbackSnapshot CaptureGitTurnRollbackSnapshot(const ChatSession& chat, int message_index);
	bool MatchesGitTurnRollbackSnapshot(const ChatSession& chat, const GitTurnRollbackSnapshot& snapshot);
	bool ApplyGitTurnRollbackSnapshot(ChatSession& live_chat, const GitTurnRollbackSnapshot& before,
	                                  const ChatSession& persisted_after, const std::string& checkpoint_sha, const std::string& head_sha = {});

	struct GitWorktreeCreationIntent
	{
		std::filesystem::path source;
		std::filesystem::path repository;
		std::filesystem::path worktree;
		std::string branch;
		std::string base_sha;
		bool managed_repository = false;
		std::string operation_id;
		std::string control_token;
		std::string operation_state = "pending";
	};
	using GitWorktreeIntentRecorder = std::function<bool(const GitWorktreeCreationIntent&, std::string&)>;
	std::string RemoteWorktreeHostIdentity(const ExecutionHost& host);
	std::string RemoteWorktreeStableHostIdentity(const ExecutionHost& host);

	/// <summary>Pending explicit-base creation never silently falls back to an unisolated launch.</summary>
	bool ValidatePendingGitBaseOverrideScope(const AppState& app, const ChatSession& chat, std::string& error);

	/// InProgress: an earlier process may still be running `git worktree add` for this intent.
	enum class FailedWorkspaceIntent { Preserved, InProgress, Cleared };
	/// Journals older than the epoch are treated as an earlier process's; returns the previous epoch.
	std::filesystem::file_time_type SetWorkspaceIntentProcessEpochForTests(std::filesystem::file_time_type epoch);

	class GitWorktreeService
	{
	  public:
		explicit GitWorktreeService(std::function<void(GitWorktreeCleanupStage)> cleanup_hook_for_tests = {})
		    : m_cleanup_hook_for_tests(std::move(cleanup_hook_for_tests)) {}
		/// Background-only inspection. Removal requires a separate exclusive workspace lease and fresh reference validation.
		/// Refuses a worktree that holds any work, unless `work` is given to describe it.
		bool InspectRetentionCandidate(const std::filesystem::path& data_root, const std::filesystem::path& source_root,
		    const std::filesystem::path& worktree, const std::vector<std::filesystem::path>& protected_paths,
		    GitWorktreeRetentionCandidate& candidate, std::stop_token stop_token = {}, int retention_days = 14, GitWorktreeUnsavedWork* work = nullptr) const;
		/// Requires the live data-root gate's exclusive lease and freshly captured references. Keeps the branch and its commits.
		/// Work in the worktree is only removed with `answered_state`, the state the person was shown when they chose to remove it.
		bool RemoveRetentionCandidate(const std::filesystem::path& data_root, const std::filesystem::path& source_root,
		    const GitWorktreeRetentionCandidate& candidate, const std::vector<std::filesystem::path>& protected_paths,
		    const WorkspaceLeaseGate::Lease& lease, std::stop_token stop_token = {}, int retention_days = 14, std::filesystem::path* tombstone_out = nullptr, const std::string& answered_state = {}) const;
		/// Saves the uncommitted and new files, proves the copy by rebuilding the whole worktree from it in a second checkout, and
		/// only then moves the worktree aside for FinishWorktreeTombstone. On any doubt nothing is removed and `error` says why.
		bool SaveChangesAndRemoveWorktree(const std::filesystem::path& data_root, const std::filesystem::path& source_root,
		    const GitWorktreeRetentionCandidate& candidate, const std::vector<std::filesystem::path>& protected_paths,
		    const WorkspaceLeaseGate::Lease& lease, int retention_days, const std::string& answered_state,
		    std::filesystem::path& tombstone, std::string& error, std::stop_token stop_token = {}) const;
		/// Puts the worktree back where it was, on its branch, with the same staged, changed and new files, then drops the saved copy.
		bool RestoreSavedWorktree(const std::filesystem::path& data_root, const SavedWorktreeChanges& saved, std::string& error, std::stop_token stop_token = {}) const;
		/// Background-only inspection of a plain-folder snapshot repository (`worktrees/<key>/managed-repository-<id>`) that has no
		/// linked worktree, no uncommitted or ignored files, no ref with commits beyond its snapshot and no activity within the retention period.
		/// The caller also refuses snapshots that belong to a known chat.
		bool InspectManagedSnapshotRetentionCandidate(const std::filesystem::path& data_root, const std::filesystem::path& repository,
		    const std::vector<std::filesystem::path>& protected_paths, GitWorktreeRetentionCandidate& candidate,
		    std::stop_token stop_token = {}, int retention_days = 14) const;
		/// Requires the exclusive lease; re-inspects and removes the snapshot repository only when nothing changed.
		bool RemoveManagedSnapshotRetentionCandidate(const std::filesystem::path& data_root, const GitWorktreeRetentionCandidate& candidate,
		    const std::vector<std::filesystem::path>& protected_paths, const WorkspaceLeaseGate::Lease& lease,
		    std::stop_token stop_token = {}, int retention_days = 14) const;
		/// Selects only a settled, clean, unshared local linked worktree and preserves its cwd and history.
		bool ListChatBranches(const AppState& app, const ChatSession& chat, std::vector<GitChatBranch>& branches, bool& svn, std::string& error) const;
		bool ValidateChatBranchSelection(const AppState& app, const ChatSession& chat, const std::string& branch, bool create, std::string& error) const;
		bool SwitchChatBranch(AppState& app, ChatSession& chat, const std::string& branch, bool create, std::string& error) const;
		/// <summary>True until the chat has a user message; a new branch chosen now is saved as pending and created on first send.</summary>
		static bool BranchCreationWaitsForFirstMessage(const ChatSession& chat);
		/// Why a prompt cannot start this chat yet: only the user's own first message, goal or terminal creates the new
		/// branch chosen for it. Empty when no such branch waits.
		static std::string PendingBranchSendRefusal(const ChatSession& chat);
		GitWorktreeStatus Status(const AppState& app, const ChatSession& chat) const;
		/// Creates the saved default worktree before a new local chat launches a provider.
		bool PrepareForFirstLaunch(AppState& app, ChatSession& chat, std::string* error_out = nullptr) const;
		GitWorktreeOperationResult CreateForChat(AppState& app, ChatSession& chat) const;
		/// Creates Git artifacts on an owned worker snapshot; records intent before mutation and never saves chat history.
		GitWorktreeOperationResult PrepareForChat(AppState& snapshot, ChatSession& metadata, const GitWorktreeIntentRecorder& record, std::stop_token stop, bool explicit_create = false) const;
		bool ValidateRemotePreparedWorkspace(const ExecutionHost& host, const std::filesystem::path& root, const std::filesystem::path& receipt, const ChatSession& metadata, std::string& error, std::stop_token stop = {}, bool* definite_failure_out = nullptr) const;
		/// Validates only an owned journal whose planned artifacts have not been created; never accepts it as a ready workspace.
		bool ValidateUncreatedWorkspaceIntent(const std::filesystem::path& root, const std::filesystem::path& receipt, const ChatSession& metadata, std::string& error, std::stop_token stop = {}) const;
		/// Settles this chat's recorded intent after a failed creation. Cleared means nothing of it remains: an absent or
		/// interrupted worktree is removed only when every file matches the base commit, anything else is moved aside and named
		/// in notice, and a branch still at the base is deleted. A finished worktree, branch work or a managed repository stays Preserved.
		FailedWorkspaceIntent ClearFailedWorkspaceIntent(const std::filesystem::path& root, const std::filesystem::path& receipt, const std::string& receipt_text, const ChatSession& metadata, std::string& notice, std::stop_token stop = {}) const;
		/// True while Git's creation lock is present, so a worktree interrupted mid-checkout is never accepted as ready.
		bool WorkspaceCreationUnfinished(const std::filesystem::path& worktree, std::stop_token stop = {}) const;
		bool ValidatePreparedWorkspace(const std::filesystem::path& root, const std::filesystem::path& receipt, const ChatSession& metadata, std::string& error, std::stop_token stop = {}) const;
		GitWorktreeOperationResult CreateBranchForChat(const AppState& app, const ChatSession& source, ChatSession& branch, const std::string& checkpoint_sha) const;
		bool RemoveUnusedBranchWorktree(const AppState& app, const ChatSession& branch, std::string* error_out = nullptr) const;
		GitWorktreeOperationResult DiscardChatChanges(AppState& app, ChatSession& chat, const std::string& answered_state = {}) const;
		GitWorktreeOperationResult PortChatChanges(AppState& app, ChatSession& chat) const;
		GitWorktreeOperationResult PortCommittedChanges(AppState& app, const ChatSession& chat, std::stop_token stop) const;
		bool CanCheckpointTurn(const AppState& app, const ChatSession& chat, std::string* reason_out = nullptr, std::stop_token stop_token = {}) const;
		/// Async snapshots set persist_chat=false; the UI owner merges and saves checkpoint metadata.
		GitTurnCheckpointResult CreateTurnCheckpoint(AppState& app, ChatSession& chat, int assistant_message_index, std::stop_token stop_token = {}, bool persist_chat = true, const std::string& turn_start_sha = {}) const;
		/// The isolated worktree's current commit; empty when there is none or it cannot be read.
		std::string WorktreeHead(const AppState& app, const ChatSession& chat, std::stop_token stop_token = {}) const;
		GitTurnCheckpointResult PreviewTurnRollback(const AppState& app, const ChatSession& chat, int assistant_message_index) const;
		/// `undo_commits` also removes the commits made during the turn, where the preview allows it.
		GitTurnCheckpointResult RollbackTurn(AppState& app, ChatSession& chat, int assistant_message_index, bool undo_commits = false) const;
	  private:
		std::function<void(GitWorktreeCleanupStage)> m_cleanup_hook_for_tests;
		GitWorktreeOperationResult CreateForChatCore(AppState& app, ChatSession& chat, bool persist, const GitWorktreeIntentRecorder& record, std::stop_token stop, bool automatic_unborn_snapshot = false) const;
	};
} // namespace uam
