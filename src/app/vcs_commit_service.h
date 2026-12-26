#pragma once

#include "app/svn_failure.h"
#include "common/state/app_state.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace uam
{
	/// <summary>Captures only repository/provider context, never transcript or tool payloads.</summary>
	ChatSession CaptureVcsChatContext(const ChatSession& chat);

	enum class ChatBaselineReadiness { Pending, Ready, Unavailable, Failed };

	/// <summary>Start one snapshot worker per chat; provider launches wait for its durable result.</summary>
	ChatBaselineReadiness PrepareChatRepositoryBaseline(AppState& app, const ChatSession& chat, std::string* error_out = nullptr, std::shared_ptr<std::stop_source>* cancellation_out = nullptr, bool retry_failed = false);
	void CancelChatRepositoryBaseline(AppState& app, const std::string& chat_id);
	/// <summary>For a deleted chat: cancels a running capture and removes an SVN baseline's record and saved file copies.</summary>
	void DeleteChatRepositoryBaseline(AppState& app, const std::string& chat_id);
	ChatBaselineReadiness WaitForChatRepositoryBaseline(const std::shared_ptr<ChatBaselinePreparation>& task, std::stop_token cancellation, std::string* error_out);

	enum class VcsType
	{
		Git,
		Svn
	};

	struct VcsChangedFile
	{
		std::string path;
		std::string status;
		bool staged = false;
		int additions = 0;
		int deletions = 0;
		bool binary = false;
		std::string content_fingerprint;
		std::string previous_path;
		/// SVN: an unchanged item of `svn:externals`, or anything inside an external folder. It belongs to another working copy, so it
		/// is no local change of this one. A changed file external is not marked: svn keeps it in this working copy.
		bool external = false;
		/// SVN: the other side of a move, as svn printed it (`../a` when it is outside the workspace). A replaced item can have both.
		std::string moved_from;
		std::string moved_to;
		/// SVN: paths that must be committed with this one, such as the other side of its move or the copied folder it is in.
		/// One that is not in the list of changed files means this row cannot be committed from this workspace.
		std::vector<std::string> commit_with;
		/// SVN: why this row cannot be committed as it stands, for the person; empty when it can. Conflicts and externals show in `status`.
		std::string commit_blocked;
		/// SVN: a folder rather than a file. An unversioned folder on another computer is not recognised.
		bool folder = false;
		/// SVN: a deleted, copied, moved or replaced folder. SVN commits it whole, with contents the list does not show.
		bool whole_folder = false;
		/// SVN tree conflict: an update brought in an item where this unversioned one was. svn has scheduled the repository's for
		/// deletion, so the conflict is settled by keeping either version, never by leaving it as it is.
		bool blocks_incoming = false;
	};

	/// Both Git and SVN files claim the workspace. `follow` is what the person chose: `git`, `svn`, `svn-git` for SVN
	/// through Git, or empty while UAM waits for the choice and follows neither.
	struct VcsConflictStatus
	{
		std::string directory;
		std::string git_path;
		std::string svn_path;
		std::string follow;
	};

	struct VcsCommitStatus
	{
		bool available = false;
		std::vector<VcsType> vcs_types;
		VcsType active_vcs_type = VcsType::Git;
		std::string workspace_directory;
		std::string branch_or_revision;
		/// SVN, context-only reads: the working copy's repository-relative URL (`^/branches/x`), which the sidebar shows as
		/// the chat's branch. Empty when svn could not say.
		std::string svn_location;
		std::vector<VcsChangedFile> changed_files;
		bool line_stats_ready = true;
		std::string warning;
		std::string error;
		/// The chat comparison has no usable baseline: Retry cannot help, unlike any other read failure in `error`.
		bool baseline_unavailable = false;
		/// A merge is waiting to be committed or aborted. Git: MERGE_HEAD exists, even once every conflict is staged.
		/// SVN: the working copy's root has an uncommitted `svn:mergeinfo` change.
		bool merge_in_progress = false;
		/// Git: the checkout is not on a branch, so `branch_or_revision` is a commit and a merge has nothing to merge into.
		bool detached_head = false;
		/// SVN: unversioned files svn left beside a conflict (`.mine`, `.rN`, `.prej`), in status spelling. They are left
		/// out of `changed_files` and a commit refuses them.
		std::vector<std::string> conflict_leftovers;
		/// SVN: conflicts exist but their leftover files could not be read, so a commit refuses every unversioned file.
		bool conflict_leftovers_unknown = false;
		/// Set when the workspace is a UAM local snapshot: a hidden Git copy of a plain folder (`folder`) or an SVN working
		/// copy (`svn`). Commits here stay in the copy; SVN history and update run against `snapshot_source_directory`.
		std::string snapshot_source_kind;
		std::string snapshot_source_directory;
		/// The source system's read and update capabilities offered for that source (`history`, `update`, `originComparison`).
		std::vector<std::string> snapshot_source_capabilities;
		std::optional<VcsConflictStatus> conflict;
	};

	struct VcsCommitResult
	{
		bool ok = false;
		VcsCommitStatus status;
		std::string message;
		std::string error;
	};

	struct VcsCommitMessageSuggestion
	{
		bool ok = false;
		std::string title;
		std::string description;
		std::string error;
	};

	/// <summary>One path a revision changed. Revisions are opaque strings so a later system can use hashes.</summary>
	struct VcsHistoryPath
	{
		std::string action;
		/// Repository path as the system reports it (SVN: absolute within the repository, such as `/trunk/a.txt`).
		std::string path;
		std::string kind;
		std::string copy_from_path;
		std::string copy_from_revision;
	};

	struct VcsHistoryEntry
	{
		std::string revision;
		std::string author;
		/// ISO 8601 UTC as reported by the system.
		std::string date;
		std::string message;
		std::vector<VcsHistoryPath> paths;
		/// Changed paths left out of `paths` to keep the reply bounded.
		std::size_t paths_omitted = 0;
	};

	struct VcsHistoryRequest
	{
		/// Empty for the newest page; otherwise the `next` cursor of the previous page.
		std::string before;
		int limit = 50;
		/// Optional text the system matches against author, date, message and changed paths.
		std::string search;
	};

	struct VcsHistoryPage
	{
		std::vector<VcsHistoryEntry> entries;
		/// Cursor for the following page; empty at the end of history.
		std::string next;
		/// Filled on the newest page: the working copy's revision and its location in the repository.
		std::string working_revision;
		std::string location;
		/// Filled on the newest page: identifies the repository for per-repository settings.
		std::string repository_root;
		std::string repository_uuid;
		std::string error;
	};

	/// <summary>How a branch or tag relates to the path it was copied from, for the history graph. `view` selects one
	/// part: `summary` (the copy point and the origin revisions it lacks), `ahead` (a page of its own revisions since
	/// the copy) or `behind` (details for the listed origin revisions).</summary>
	struct VcsOriginRequest
	{
		std::string view = "summary";
		std::string before;
		int limit = 50;
		/// `behind`: revisions taken from the summary's list.
		std::vector<std::string> revisions;
	};

	struct VcsOriginReply
	{
		std::string error;
		/// Empty `origin_path` means this line of history was not copied from anywhere (a main line).
		std::string branch_path;
		std::string origin_path;
		std::string copy_revision;
		std::string origin_revision;
		/// Origin revisions SVN's merge tracking would still merge, newest first.
		std::vector<std::string> behind_revisions;
		/// The branch records a merge from the origin, so `behind_revisions` already leaves out what was merged at its root.
		bool merges_recorded = false;
		/// Merge tracking could not be read; `behind_revisions` is every origin revision since the copy.
		bool behind_from_log = false;
		VcsHistoryPage page;
	};

	/// <summary>One "open in" action for the commit panel: `browser` opens `url`, the repository's web page; `reveal` shows the
	/// workspace folder in the file manager. A non-empty `disabled_reason` keeps the action visible but unavailable.</summary>
	struct VcsOpenInAction
	{
		std::string id;
		std::string label;
		std::string url;
		std::string disabled_reason;
	};

	struct VcsOpenInReply
	{
		std::string error;
		std::vector<VcsOpenInAction> actions;
	};

	struct VcsUpdateResult
	{
		bool ok = false;
		/// The update finished but left conflicts for the user to resolve.
		bool conflicts = false;
		std::string revision;
		std::string output;
		/// The update finished but something it touches did not, such as an external that could not be updated.
		std::vector<std::string> warnings;
		std::string error;
	};

	struct VcsResolveResult
	{
		bool ok = false;
		std::string output;
		std::string error;
	};

	/// <summary>What the workspace can merge from. SVN: its origin (a sync merge), or a branch copied from this main line
	/// (a reintegrate merge). Git: another local branch, with only `path` set.</summary>
	struct VcsMergeSource
	{
		/// SVN: repository path, such as `/trunk` or `/branches/feature-x`. Git: the branch name.
		std::string path;
		bool reintegrate = false;
		/// Revisions merge tracking still has to merge from it.
		std::size_t eligible = 0;
		/// Why it cannot be merged now; empty when it can.
		std::string blocked;
	};

	/// <summary>One branch merge operation in the chat's workspace.</summary>
	struct VcsMergeRequest
	{
		enum class Kind
		{
			/// Merge `branch` into the current branch. SVN also needs `revision` from a Preview of the same source.
			Merge,
			/// Abandon the merge in progress. Files the person created are kept.
			Abort,
			/// Commit the merge in progress as a whole, with `message` or the system's own merge message when empty.
			Commit,
			/// List what the workspace can merge from.
			Sources,
			/// SVN: dry run of merging `branch`, pinning the repository revision a following Merge uses.
			Preview,
		};
		Kind kind = Kind::Merge;
		std::string branch;
		std::string message;
		std::string revision;
		/// SVN: the saved repository layouts, to recognise main lines, branches and tags.
		std::vector<SvnRepositoryLayout> layouts;
	};

	struct VcsMergeResult
	{
		bool ok = false;
		/// The merge stopped with conflicts: the workspace is mid-merge until the person resolves and commits, or aborts.
		bool conflicts = false;
		/// Workspace-relative paths left conflicted, when `conflicts` is set.
		std::vector<std::string> conflicted_files;
		/// Git: the current branch already held everything on the chosen branch, so nothing changed.
		bool up_to_date = false;
		/// The merge commit after a clean merge or a committed one; for an SVN Preview, the pinned repository revision.
		std::string revision;
		/// After an abort: tracked files that still differ from the commit before the merge. Git's abort keeps edits that
		/// were never staged, such as a resolution in progress, so the person is told rather than told all is restored.
		/// SVN: the person's own files that the abort kept and that are unversioned now.
		/// After a committed Git merge: submodules whose folder is on another commit than the merge recorded.
		std::vector<std::string> remaining_files;
		/// Sources: where a merge goes (SVN: the working copy's repository path, Git: the current branch) and what it can merge from.
		std::string target;
		std::vector<VcsMergeSource> sources;
		/// SVN Preview: what the merge would do, one row per path with svn's action letter.
		std::vector<VcsHistoryPath> previewed;
		/// SVN Merge: incoming paths svn left out because something it does not track was in the way. The merge is not complete.
		std::vector<std::string> skipped;
		/// SVN Preview and Merge: svn stops at the first conflicts when it merges in steps, so the source has later revisions that
		/// this merge does not bring in. Merging again after this one is resolved and committed brings them in.
		bool revisions_left = false;
		/// SVN Commit: refused because this branch has newer commits; Update runs despite the merge, and then the commit can.
		bool update_needed = false;
		std::string output;
		std::string error;
	};

	/// <summary>Runs one system's client with `args` in the captured workspace, locally or on its SSH host, honouring the caller's cancellation.</summary>
	using VcsCommandRunner = std::function<ProcessExecutionResult(const std::vector<std::string>& args, int timeout_ms)>;
	/// <summary>Runs `git args...` as argv in a workspace on this computer, with UAM's Git safety options.</summary>
	VcsCommandRunner LocalGitRunner(std::filesystem::path workspace, std::stop_token stop);
	/// <summary>Why merging `ref` into the current branch would lose local files, naming them; empty when it would not. Git
	/// silently replaces or deletes ignored files in a merge's way, so every merge UAM runs checks this first.</summary>
	std::string GitMergeOverwriteRefusal(const VcsCommandRunner& run, const std::string& ref);
	/// <summary>The same for resetting a worktree without tracked changes to `ref`.</summary>
	std::string GitResetOverwriteRefusal(const VcsCommandRunner& run, const std::string& ref);

	std::string VcsTypeToString(VcsType type);
	VcsType VcsTypeFromString(std::string_view value);

	/// <summary>Runs `svn args...` as argv (no shell) in `cwd` with uam::vcs::SvnEnvironment (a UTF-8 locale, and batch-mode ssh
	/// unless SVN_SSH is set); a missing client gets a clear error.</summary>
	ProcessExecutionResult RunSvn(const std::filesystem::path& cwd, const std::vector<std::string>& args, int timeout_ms = 120000, std::stop_token stop = {});
	/// <summary>Runs `svnversion args...` the same way; it reports the working copy's revision range (`3:5` when mixed).</summary>
	ProcessExecutionResult RunSvnVersion(const std::filesystem::path& cwd, const std::vector<std::string>& args, int timeout_ms = 120000, std::stop_token stop = {});
	/// <summary>True while the chat's agent or CLI terminal has work running in its workspace.</summary>
	bool VcsChatRuntimeBusy(const AppState& app, const std::string& chat_id);
	/// <summary>Why a merge, or aborting one, may not start for the live chat now; empty when it may. Checked against live state
	/// before the work is queued, because the worker only sees a snapshot.</summary>
	std::string VcsMergeRefusal(const AppState& app, const ChatSession& chat, VcsType type);
	/// <summary>Whether two workspace folders are or contain one another, with the chat's host's case rule.</summary>
	bool VcsWorkspacesOverlap(const AppState& app, const ChatSession& chat, const std::filesystem::path& left, const std::filesystem::path& right);
	/// <summary>True while a branch switch replaces files in `directory` on that computer (AppState::branch_switch_folders).
	/// Chats created or moved into it meanwhile wait for the switch; every other folder stays usable.</summary>
	bool VcsFolderBeingSwitched(const AppState& app, std::string_view execution_host_id, const std::filesystem::path& directory);
	bool VcsWorkingCopyBeingSwitched(const AppState& app, const ChatSession& chat);
	/// <summary>The chat and every other chat whose workspace is or overlaps `workspace`, the working copy an operation
	/// rewrites files in, go into `fenced`; returns a refusal when one of them is working or already inside another
	/// operation, or a chat isolated in a snapshot of it is porting back. `action` completes "stop it before …".</summary>
	std::string VcsFenceWorkingCopySharers(const AppState& app, const ChatSession& chat, const std::filesystem::path& workspace, std::string_view action, std::vector<std::string>& fenced);

	/// <summary>How long a command on an SSH host is looked for again after its connection drops.</summary>
	void SetRemoteVcsReconnectWindowForTests(std::chrono::milliseconds window);

	class VcsCommitService
	{
	  public:
		/// <summary>`storage_failed_out` tells a record UAM could not save, which a retry can fix, from a repository Git could not read.</summary>
		bool CaptureChatBaseline(const AppState& app, const ChatSession& chat, std::string* error_out = nullptr, std::stop_token cancellation = {}, bool* storage_failed_out = nullptr) const;
		VcsCommitStatus Status(const AppState& app, const ChatSession& chat, VcsType requested_type = VcsType::Git, bool include_line_stats = true, std::string_view comparison_ref = {}, bool context_only = false) const;
		std::string Diff(const AppState& app, const ChatSession& chat, const std::string& path, VcsType type, std::string* error_out = nullptr, std::string_view comparison_ref = {}) const;
		VcsCommitResult Commit(const AppState& app, const ChatSession& chat, VcsType type, const std::string& message, const std::vector<std::string>& files) const;
		/// <summary>One page of the workspace path's history, newest first. Never blocks beyond the system's client; `stop` ends it early.</summary>
		VcsHistoryPage History(const AppState& app, const ChatSession& chat, VcsType type, const VcsHistoryRequest& request, std::stop_token stop = {}) const;
		/// <summary>The patch one revision applied to one repository path taken from that revision's history entry.</summary>
		std::string RevisionDiff(const AppState& app, const ChatSession& chat, VcsType type, const std::string& revision, const std::string& path, std::string* error_out = nullptr, std::stop_token stop = {}) const;
		/// <summary>Updates the working copy to the newest revision, postponing conflicts; never commits or discards local changes.</summary>
		VcsUpdateResult Update(const AppState& app, const ChatSession& chat, VcsType type, std::stop_token stop = {}) const;
		/// <summary>Marks one conflicted workspace-relative path resolved: `working` keeps the file as it is now, `theirs-full`
		/// takes the repository's version and `mine-full` keeps the local version, each for the whole file.</summary>
		VcsResolveResult Resolve(const AppState& app, const ChatSession& chat, VcsType type, const std::string& path, const std::string& accept, std::stop_token stop = {}) const;
		/// <summary>Merges the local branch `branch` into the workspace's current branch with a merge commit. Refuses a detached
		/// HEAD, uncommitted changes, a merge already in progress or an untracked or ignored file in its way; on conflicts
		/// stops and lists them. Never pushes.</summary>
		VcsMergeResult Merge(const AppState& app, const ChatSession& chat, VcsType type, const std::string& branch, std::stop_token stop = {}) const;
		/// <summary>Abandons the merge in progress, restoring tracked files to their state before the merge. Refuses when that
		/// would replace or delete an untracked or ignored file, or an ignored one changed while in conflict.</summary>
		VcsMergeResult AbortMerge(const AppState& app, const ChatSession& chat, VcsType type, std::stop_token stop = {}) const;
		/// <summary>Runs one merge operation; Merge and AbortMerge are its two common forms.</summary>
		VcsMergeResult RunMerge(const AppState& app, const ChatSession& chat, VcsType type, const VcsMergeRequest& request, std::stop_token stop = {}) const;
		/// <summary>Compares the workspace's branch or tag with the path it was copied from; see VcsOriginRequest.</summary>
		VcsOriginReply Origin(const AppState& app, const ChatSession& chat, VcsType type, const VcsOriginRequest& request, std::stop_token stop = {}) const;
		/// <summary>The system's "open in" actions for the chat's workspace; reads the repository address, so call it on a worker.</summary>
		VcsOpenInReply OpenIn(const AppState& app, const ChatSession& chat, VcsType type, std::stop_token stop = {}) const;
		VcsCommitMessageSuggestion GenerateMessage(const AppState& app, const ChatSession& chat, VcsType type, const std::vector<std::string>& files) const;
		static std::string BuildCommitMessagePromptForTests(const VcsCommitStatus& status, const std::vector<std::string>& selected_files);
		static VcsCommitMessageSuggestion ParseWorkerOutputForTests(const std::string& output, std::string_view worker_provider_id = {});
		/// <summary>Runs the remote (no local filesystem) SVN selection scheduler against an injected `svn args...` runner.</summary>
		static bool CommitSvnSelectionForTests(const std::function<ProcessExecutionResult(const std::vector<std::string>&)>& svn, const std::string& message, const std::vector<std::string>& files, std::string& error);
		/// <summary>Applies SVN line counts to status rows through an injected `svn args...` runner.</summary>
		/// <summary>Overrides the SVN chat baseline's limits (all files and bytes, one unversioned folder's, capture time).</summary>
		static void SetSvnBaselineLimitsForTests(std::size_t files, std::uintmax_t bytes, std::size_t folder_files, std::uintmax_t folder_bytes, std::chrono::milliseconds time_budget);
		static void ResetSvnBaselineLimitsForTests();
		static void ApplySvnLineStatsForTests(const std::function<ProcessExecutionResult(const std::vector<std::string>&)>& svn, std::vector<VcsChangedFile>& files);
	};
} // namespace uam
