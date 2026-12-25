#pragma once

#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

struct ChatSession;
struct ChatFolder;
struct SvnRepositoryLayout;

namespace uam
{
	struct SvnBranchScope
	{
		std::filesystem::path directory;
		std::filesystem::path folder;
		std::vector<std::filesystem::path> other_workspaces;
		bool editable = false;
		/// Empty for this computer; otherwise the SSH execution host whose working copy this is. A remote scope compares its
		/// paths as the host spells them (no local file-system checks) and runs svn through that host's runner.
		std::string host;
	};

	struct SvnBranchContext
	{
		std::string directory, url, repository, uuid, revision, parent, repository_revision;
		bool operator==(const SvnBranchContext&) const = default;
	};

	struct SvnBranchChoice
	{
		std::string name, path;
		bool current = false;
		/// The folder's last-changed revision when listed; discovery lists newest first.
		std::string revision;
	};

	struct SvnBranchResult
	{
		bool ok = false;
		SvnBranchContext context;
		std::vector<SvnBranchChoice> branches;
		std::string error;
		/// Discovery is read-only, so it lists a working copy other chats also use; switching and creating there are refused
		/// with this reason, which the pickers show beside the greyed choices.
		std::string switch_refusal;
	};

	/// The adapter runs `svn args...` (argv only; a first argument `svnversion` runs that tool instead) within `timeout_ms`, fills `output` and returns true on success. On failure
	/// it may set `failure` to one line for the person, which the service adds to its own refusal.
	using SvnBranchRunner = std::function<bool(const std::vector<std::string>& args, int timeout_ms, std::string& output, std::string& failure)>;
	/// RunSvn-backed adapter: the shared SVN environment, `stop` ends a read or a switch in flight (never a command
	/// SvnCommandRunsToItsEnd names), failures read as SvnFailureMessage and are logged.
	SvnBranchRunner CreateSvnBranchRunner(std::stop_token stop = {});

	/// Captures local workspace ownership using the same projection as the composer bridge.
	SvnBranchScope BuildSvnBranchScope(bool enabled, const ChatSession&, const std::vector<ChatFolder>&,
	    const std::vector<ChatSession>& references);

	/// Explicit repository-relative parent; no trunk/branches convention or checkout is inferred. Folders are listed by
	/// last-changed revision, newest first. With `layouts`, listing the layout's branches folder also offers the main line
	/// (trunk), so it can be switched back to from the same list.
	SvnBranchResult DiscoverSvnBranches(const SvnBranchScope&, const std::string& parent, const SvnBranchRunner&,
	    const std::vector<SvnRepositoryLayout>* layouts = nullptr);
	/// Rechecks working-copy identity, clean status, foreign users and pinned discovery before switch. Foreign users refuse
	/// before any svn command runs. A switch that fails or is stopped is followed by `svn cleanup`, never a rollback: the
	/// working copy is then unlocked but part way, and choosing either folder again here finishes the switch or goes back.
	SvnBranchResult SwitchSvnBranch(const SvnBranchScope&, const SvnBranchContext& expected,
	    const std::string& path, const SvnBranchRunner&, const std::vector<SvnRepositoryLayout>* layouts = nullptr);

	/// Whether an incomplete working copy was left by a stopped update, not by a stopped switch: something that follows its own
	/// branch is still at another revision than the folder itself. A stopped switch leaves nothing of the kind, as what it did
	/// not reach follows the previous branch. `revisions` is the output of `svn info --show-item revision --depth infinity`,
	/// which may be cut off; `switched` holds the paths in that folder that follow another branch.
	bool SvnUpdateStopped(std::string_view revisions, std::vector<std::string> switched);

	/// Where a new branch starts: the working copy's own URL at its revision, or the main line (trunk) at the repository's newest revision.
	enum class SvnBranchSource
	{
		WorkingCopy,
		MainLine,
	};

	struct SvnBranchCreateRequest
	{
		std::string name;
		SvnBranchSource source = SvnBranchSource::WorkingCopy;
		/// One line; the commit message of the server-side copy.
		std::string message;
	};

	/// Repository-relative (`^/...`) folders that branch creation uses for a working copy, from the repository's layout.
	struct SvnBranchLocations
	{
		bool ok = false;
		std::string branches, main_line;
	};

	/// Reads the layout saved for the working copy's repository (root URL or UUID; `trunk`/`branches` otherwise). When the
	/// working copy sits under a project folder (`^/shop/trunk/...`), both folders are under that project folder too.
	SvnBranchLocations SvnBranchLocationsFor(const SvnBranchContext&, const std::vector<SvnRepositoryLayout>&);
	/// Same working copy: directory, URL, repository root, UUID and revision; the listed parent and its revision are ignored.
	bool SameSvnWorkingCopy(const SvnBranchContext&, const SvnBranchContext&);
	/// Name and message checks that need no repository access; `error` is one line for the person.
	bool ValidSvnBranchCreate(const SvnBranchCreateRequest&, std::string& error);
	/// What a creation did to the repository, for the diagnostic log and the reply.
	enum class SvnBranchCreateOutcome
	{
		/// Refused before anything was committed.
		Refused,
		/// The copy failed and the branch is confirmed absent.
		NotCreated,
		/// The repository may have changed in an unconfirmed way (no confirmation, or a copy nested into another folder).
		NeedsInspection,
		/// Committed; the working copy was not found to be on the new branch.
		CreatedNotSwitched,
		CreatedAndSwitched,
	};

	struct SvnBranchCreateResult : SvnBranchResult
	{
		SvnBranchCreateOutcome outcome = SvnBranchCreateOutcome::Refused;
	};

	/// Copies the chosen source to `^/<branches>/<name>` on the server (one commit, pinned source revision, never `--parents`),
	/// confirms that commit from the repository log, then switches the working copy straight to that commit with the folder
	/// switch's checks. The working copy must still match `expected` (directory, URL, repository, UUID and revision) and be
	/// clean before anything is committed. On success `branches` holds the new branch, marked current; after a commit whose
	/// switch was not confirmed it holds the branch, marked current only when the working copy was read back at it, and `error`
	/// says the branch was created and where the working copy is.
	SvnBranchCreateResult CreateSvnBranch(const SvnBranchScope&, const SvnBranchContext& expected, const SvnBranchCreateRequest&,
	    const std::vector<SvnRepositoryLayout>&, const SvnBranchRunner&);

	/// <summary>True for the svn commands branch selection and creation run that change the repository or the working copy
	/// (`copy` commits, `switch` rewrites the working copy). A runner that can be stopped never starts one after the stop.</summary>
	bool SvnCommandChangesRepository(const std::vector<std::string>& args);
	/// <summary>True for the svn commands a stop must not end: a `copy` commit, the `log` read that confirms it and the
	/// `cleanup` that unlocks the working copy after a stopped switch. All have short limits, unlike a `switch`.</summary>
	bool SvnCommandRunsToItsEnd(const std::vector<std::string>& args);
}
