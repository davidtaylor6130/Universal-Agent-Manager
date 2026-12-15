#pragma once

#include "app/git_worktree_service.h"
#include "app/svn_branch_service.h"
#include "app/vcs_commit_service.h"
#include "common/vcs/vcs_provider_declaration.h"

#include <filesystem>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace uam
{
	class RemoteVcsContext;

	/// <summary>Why a remote detection probe could not say whether a system is present.</summary>
	enum class RemoteProbeFailure
	{
		None,
		TimedOut,
		LostConnection,
	};

	struct VcsStatusRequest
	{
		const AppState& app;
		const ChatSession& chat;
		bool include_line_stats;
		std::string_view comparison_ref;
		bool context_only;
	};

	/// <summary>Identity of the place a located branch listing was read from. A later selection echoes it back, and the
	/// system refuses it when the working copy has moved since. Only SVN locates its listing today.</summary>
	using VcsBranchContext = SvnBranchContext;

	struct VcsBranch
	{
		std::string name;
		/// Repository path of the choice in a located listing; empty for a named branch.
		std::string path;
		bool current = false;
		/// Located listing: the choice's last-changed revision, newest listed first. Empty for a named branch.
		std::string revision;
	};

	struct VcsBranchListing
	{
		bool ok = false;
		std::string error;
		/// The system that answered. Git's listing answers SVN, with no branches, for an SVN working copy so the picker can switch selector.
		VcsType type = VcsType::Git;
		std::vector<VcsBranch> branches;
		VcsBranchContext context;
		/// A located listing that can create branches: where a new branch goes and the main line it can start from, both
		/// repository-relative. Empty when the system cannot place one here.
		SvnBranchLocations create_locations;
		/// Listed, but this workspace cannot switch or create here (another chat uses it); the reason for the greyed choices.
		std::string switch_refusal;
	};

	/// <summary>One branch choice: a branch name, or a repository path from a located listing with the context it was listed in.</summary>
	struct VcsBranchSelection
	{
		std::string branch;
		bool create = false;
		VcsBranchContext context;
		/// Creation in a located listing (SVN): the source the person chose and the commit message they confirmed.
		SvnBranchSource create_source = SvnBranchSource::WorkingCopy;
		std::string create_message;
	};

	struct VcsBranchOutcome
	{
		bool ok = false;
		std::string error;
		/// The failure is repository state that moved after the listing, not an unusable choice.
		bool conflict = false;
		/// After a switch: what the picker shows as the current choice.
		std::string branch;
		/// After a switch in a located listing: the working copy's new identity.
		VcsBranchContext context;
		/// After a switch: the chat's saved branch fields were rewritten, so the live chat takes them over.
		bool chat_updated = false;
	};

	/// <summary>One version-control system behind VcsCommitService and the chat branch picker. To add a system, declare it in
	/// vcs_provider_declaration.h, implement this interface and register it in VcsProviders(). Implementations currently
	/// live in vcs_commit_service.cpp, which alone defines RemoteVcsContext.</summary>
	class VcsProvider
	{
	  public:
		virtual ~VcsProvider() = default;

		virtual VcsType Type() const = 0;
		virtual const vcs::VcsProviderDeclaration& Declaration() const = 0;
		virtual bool Enabled(const AppSettings& settings) const = 0;

		/// <summary>`root` arrives as the workspace and is replaced only when a repository root is known.</summary>
		virtual bool DetectLocal(const std::filesystem::path& workspace, bool validate, std::filesystem::path& root) const = 0;
		/// <summary>`probe_failure` is raised (never lowered) only when the probe could not answer: it timed out or the
		/// connection was lost, so the workspace is not mistaken for one without this system.</summary>
		virtual bool DetectRemote(RemoteVcsContext& context, const std::string& workspace, std::string& root, RemoteProbeFailure& probe_failure) const = 0;

		/// <summary>Fills branch or revision and changed files for an already detected and selected system.</summary>
		virtual void PopulateLocalStatus(const VcsStatusRequest& request, const std::filesystem::path& workspace, const std::filesystem::path& root, VcsCommitStatus& status) const = 0;
		virtual void PopulateRemoteStatus(RemoteVcsContext& context, const VcsStatusRequest& request, const std::string& root, VcsCommitStatus& status) const = 0;

		/// <summary>Returns the patch for one selected path. The remote form has the caller's already validated changed-file row.</summary>
		virtual std::string LocalDiff(const AppState& app, const ChatSession& chat, const std::filesystem::path& workspace, const std::string& trimmed_path, std::string_view comparison_ref, std::string* error_out) const = 0;
		virtual std::string RemoteDiff(RemoteVcsContext& context, const AppState& app, const ChatSession& chat, const std::string& path, const VcsChangedFile& selected, std::string cwd, const std::string& comparison_ref, std::string* error_out) const = 0;

		/// <summary>Publishes the selected paths. On false, `error` is set and the system's own staging state has been restored or the failure reported in it.</summary>
		virtual bool LocalCommit(const std::filesystem::path& workspace, const std::string& message, const std::vector<std::string>& files, const VcsCommitStatus& status, ProcessExecutionResult& committed, std::string& error) const = 0;
		virtual bool RemoteCommit(RemoteVcsContext& context, std::string cwd, const std::string& message, std::vector<std::string> selected_files, const VcsCommitStatus& status, ProcessExecutionResult& committed, std::string& error) const = 0;

		/// <summary>History and Update run through `run`, which already targets the local or remote workspace, so one
		/// implementation serves both. VcsCommitService calls these only for a system that declares the matching capability.</summary>
		virtual VcsHistoryPage History(const VcsCommandRunner& run, const VcsHistoryRequest& request) const;
		virtual std::string RevisionDiff(const VcsCommandRunner& run, const std::string& revision, const std::string& path, std::string& error) const;
		virtual VcsUpdateResult Update(const VcsCommandRunner& run) const;
		/// <summary>Marks one conflicted path resolved with `accept`; empty on success, otherwise the reason.</summary>
		virtual std::string Resolve(const VcsCommandRunner& run, const std::string& path, const std::string& accept, std::string& output) const;
		virtual VcsOriginReply Origin(const VcsCommandRunner& run, const VcsOriginRequest& request) const;
		/// <summary>At most two "open in" actions (OpenIn): the repository's web page when its address is, or unambiguously maps to,
		/// an http(s) one (see vcs::BrowserUrlForRemote), and revealing the workspace folder, unavailable with a reason when
		/// `local_workspace` is false. A system without OpenIn returns none.</summary>
		virtual std::vector<VcsOpenInAction> OpenIn(const VcsCommandRunner& run, bool local_workspace) const;
		/// <summary>Runs one merge operation through `run`. Called only for a system that declares Merge.</summary>
		virtual VcsMergeResult Merge(const VcsCommandRunner& run, const VcsMergeRequest& request) const;

		// Chat branch picker operations. `snapshot` is a worker-owned copy of the settings, folders and chat references;
		// `chat` is the captured chat. Each runs on a worker thread and never touches live app state. `stop` ends the system's
		// reads in flight at shutdown; a system never stops a switch command itself once it has started.

		/// <summary>True when choices are repository paths under an explicit parent and a selection must carry the
		/// listing's context (SVN). False when choices are the repository's named branches (Git).</summary>
		virtual bool BranchesAreLocated() const = 0;
		/// <summary>True when a branch chosen for a chat with no user message is only recorded, and created when the chat
		/// starts (Git). False when creation runs as soon as it is confirmed (SVN, where it is a repository commit).</summary>
		virtual bool DefersBranchCreation() const = 0;
		/// <summary>Lists the choices for the chat's workspace; `parent` is the explicit location for a located listing.</summary>
		virtual VcsBranchListing ListBranches(const AppState& snapshot, const ChatSession& chat, const std::string& parent, std::stop_token stop = {}) const = 0;
		/// <summary>Checks a choice when the picker submits it, before any runtime is stopped.</summary>
		virtual VcsBranchOutcome CheckBranchSelection(const AppState& snapshot, const ChatSession& chat, const VcsBranchSelection& selection, std::stop_token stop = {}) const = 0;
		/// <summary>Rechecks the workspace under the exclusive workspace lease, after the chat's runtime has settled.</summary>
		virtual VcsBranchOutcome CheckBranchSwitch(const AppState& snapshot, const ChatSession& chat, const VcsBranchSelection& selection, std::stop_token stop = {}) const = 0;
		/// <summary>Switches, or creates and switches. `chat` is updated in place when the system records the branch on the chat.</summary>
		virtual VcsBranchOutcome SwitchBranch(AppState& snapshot, ChatSession& chat, const VcsBranchSelection& selection, std::stop_token stop = {}) const = 0;

		// Workspace isolation (WorkspaceIsolation): the chat's own copy of its workspace. Git isolates in a linked worktree
		// and SVN in a UAM-managed local Git snapshot of the working copy; both are carried out by GitWorktreeService, which
		// also keeps the ownership journals, retention and turn checkpoints those copies share. Callers choose the system
		// with IsolationProviderFor. Each operation has the GitWorktreeService contract of the same name.

		virtual GitWorktreeStatus IsolationStatus(const AppState& app, const ChatSession& chat) const = 0;
		/// <summary>Creates the saved default isolation before a new local chat launches a provider.</summary>
		virtual bool PrepareIsolationForFirstLaunch(AppState& app, ChatSession& chat, std::string* error_out = nullptr) const = 0;
		virtual GitWorktreeOperationResult CreateIsolation(AppState& app, ChatSession& chat) const = 0;
		/// <summary>Creates the isolation on an owned worker snapshot; records intent before mutation and never saves chat history.</summary>
		virtual GitWorktreeOperationResult PrepareIsolation(AppState& snapshot, ChatSession& metadata, const GitWorktreeIntentRecorder& record, std::stop_token stop, bool explicit_create = false) const = 0;
		virtual GitWorktreeOperationResult CreateBranchIsolation(const AppState& app, const ChatSession& source, ChatSession& branch, const std::string& checkpoint_sha) const = 0;
		virtual bool RemoveUnusedBranchIsolation(const AppState& app, const ChatSession& branch, std::string* error_out = nullptr) const = 0;
		virtual GitWorktreeOperationResult DiscardIsolatedChanges(AppState& app, ChatSession& chat) const = 0;
		/// <summary>Ports the isolated changes back to the source workspace with the configured port method.</summary>
		virtual GitWorktreeOperationResult PortIsolatedChanges(AppState& app, ChatSession& chat) const = 0;
		/// <summary>Merge or squash port of committed work; `requires_patch_port` when only a patch can carry it back.</summary>
		virtual GitWorktreeOperationResult PortCommittedChanges(AppState& app, const ChatSession& chat, std::stop_token stop) const = 0;
		/// <summary>Empty when a chat reference may name this system's isolated copy as a worktree; otherwise the reason it cannot.</summary>
		virtual std::string_view WorktreeReferenceRefusal() const = 0;
	};

	/// <summary>The system that isolates this chat's workspace: SVN for an SVN working copy (or a snapshot of one), Git
	/// otherwise, including plain folders, whose snapshot is a managed local Git repository. Only a local chat with an isolated
	/// or pending copy is checked on disk (a few file-system checks, no subprocess); any other chat gets the default system
	/// without file-system access, so UI-thread launches and deletions add no I/O.</summary>
	const VcsProvider& IsolationProviderFor(const AppState& app, const ChatSession& chat);

	/// <summary>A chat's branch or worktree reference read through the workspace's active system. On failure `error` is
	/// the user-facing refusal and `conflict` says whether the workspace state (409) rather than the request (400) refused it.</summary>
	struct VcsChatReference
	{
		bool ok = false;
		bool conflict = true;
		std::string error;
		VcsType type = VcsType::Git;
		std::string workspace_directory;
		/// Git: the current branch. SVN: the working copy's revision, as its status reports it.
		std::string branch_name;
		std::string worktree_directory;
	};
	/// <summary>`kind` is "branch" or "worktree". Runs version-control reads; call it on a worker with a snapshot.</summary>
	VcsChatReference CaptureVcsChatReference(const AppState& snapshot, const ChatSession& chat, std::string_view kind);

	/// <summary>Registered providers in detection order; the first is the default selection.</summary>
	std::span<const VcsProvider* const> VcsProviders();
	const VcsProvider& VcsProviderFor(VcsType type);
	/// <summary>The provider whose declared id is exactly `id`; the default selection otherwise.</summary>
	const VcsProvider& VcsProviderForId(std::string_view id);
	bool DeclaresCapability(const VcsProvider& provider, vcs::VcsCapability capability);
} // namespace uam
