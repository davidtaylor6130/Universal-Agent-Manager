#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <string_view>
#include <utility>
#include <vector>

/// SVN through a Git mirror that UAM owns (#521, docs/reference/svn-git-mirror-design.md). The mirror is a bare Git
/// repository under the data root with one private "bridge" SVN checkout per repository path. Creating it and Pull only
/// read from SVN; nothing here touches the person's checkout, a chat's branch or a chat's worktree.
namespace uam
{
	/// One `svn` or `git` process: argv only (the program is implied by `git`), run in `directory`, with extra
	/// environment variables. The adapter adds the shared SVN environment and Git's safety options.
	struct SvnGitMirrorCommand
	{
		bool git = false;
		std::filesystem::path directory;
		std::vector<std::string> args;
		std::vector<std::pair<std::string, std::string>> environment;
		/// A checkout or update whose time grows with the tree: no overall time limit, but stopped after
		/// `inactivity_timeout_ms` without output.
		bool long_running = false;
		int inactivity_timeout_ms = 0;
		/// The caller's stop; never set for a command that commits to SVN, which must finish once started.
		std::stop_token stop;
	};

	/// Returns true when the command exited with 0, with its standard output, unbounded, in `output`. On failure `output`
	/// holds the tool's error text, which the mirror only matches against svn's error codes; the adapter logs it, and
	/// the mirror words every message the person sees.
	using SvnGitMirrorRunner = std::function<bool(const SvnGitMirrorCommand&, std::string& output)>;
	/// Process-service adapter (RunSvn's environment, HardenedGitArgv), argv only.
	SvnGitMirrorRunner CreateSvnGitMirrorRunner();

	struct SvnGitMirrorScope
	{
		/// The resolved UAM data root; mirrors live in `<data_root>/svn-mirrors/`.
		std::filesystem::path data_root;
		/// The person's SVN working copy. It is only read (`svn info`), never updated or changed.
		std::filesystem::path checkout;
		/// SVN configuration folder whose `global-ignores` applies; empty means the person's own.
		std::filesystem::path svn_config;
		/// Stops the action between and during reads, checkouts and updates; the next action cleans the bridge up. A publish
		/// stops before its next `svn commit`; one already running is finished and recorded first.
		std::stop_token stop;
		/// A checkout or update that writes nothing for this long is stopped (a server that stopped answering).
		int inactivity_timeout_ms = 10 * 60 * 1000;
		/// The repository-relative SVN path to work on instead of the checkout's own; the chat functions set it to the path
		/// the chat was made on, so the checkout only says which repository it is (it may be switched to another path since).
		std::optional<std::string> svn_path;
	};

	/// A path in SVN whose name Git keeps for its own files (`.git` at any depth), so Git cannot hold it: the
	/// repository-relative path and the revision in which the mirror first met it.
	struct SvnGitMirrorLeftOut
	{
		std::string path;
		long long revision = 0;
	};

	struct SvnGitMirrorResult
	{
		bool ok = false;
		/// One plain line for the person when `ok` is false.
		std::string error;
		/// When `ok` is false, the step that refused and the tool's first line, for the diagnostic log only.
		std::string diagnostic;
		/// `ok` is false because the caller's stop ended the action; no change to SVN is in doubt.
		bool stopped = false;
		std::filesystem::path git_dir;
		/// Repository-relative SVN path of the checkout, decoded (`trunk`, `branches/a b`); empty for the repository root.
		std::string svn_path;
		std::string upstream_ref;
		/// The Git commit a new chat of this workspace starts from: the checkout's own revision, never HEAD.
		std::string start_commit;
		/// The revision the path has been checked up to.
		long long revision = 0;
		/// Revisions this call imported, oldest first.
		std::vector<long long> imported;
		/// The path has `svn:externals`, which the mirror does not follow.
		bool externals_skipped = false;
		/// What the mirror leaves out because Git cannot hold it: for Pull, what this call came across for the first time;
		/// otherwise everything the path has.
		std::vector<SvnGitMirrorLeftOut> left_out;
		/// `left_out` in plain words for the person, naming each path and revision; empty when nothing was left out.
		std::string warning;
	};

	/// Stops a long checkout or update that the caller cancels, or that writes nothing for `limit` (a hung server), so
	/// it never holds the mirror's lock until UAM quits. `Touch` on every output; `Token` goes to the process.
	class SvnGitMirrorActivityWatch
	{
	  public:
		SvnGitMirrorActivityWatch(std::stop_token caller, std::chrono::milliseconds limit)
		    : m_last(std::chrono::steady_clock::now().time_since_epoch().count()), m_thread([this, caller, limit](std::stop_token own)
		    {
			    while (!own.stop_requested())
			    {
				    if (caller.stop_requested())
				    {
					    m_stop.request_stop();
					    return;
				    }
				    const auto idle = std::chrono::steady_clock::now().time_since_epoch() - std::chrono::steady_clock::duration(m_last.load());
				    if (limit.count() > 0 && idle >= limit)
				    {
					    m_timed_out = true;
					    m_stop.request_stop();
					    return;
				    }
				    std::this_thread::sleep_for(std::chrono::milliseconds(20));
			    }
		    })
		{
		}
		void Touch() { m_last = std::chrono::steady_clock::now().time_since_epoch().count(); }
		std::stop_token Token() const { return m_stop.get_token(); }
		bool TimedOut() const { return m_timed_out; }

	  private:
		std::stop_source m_stop;
		std::atomic<std::chrono::steady_clock::rep> m_last;
		std::atomic<bool> m_timed_out{false};
		std::jthread m_thread;
	};

	/// Creates the mirror for the checkout's repository (keyed by root URL and UUID) or attaches the checkout's path to an
	/// existing one at the checkout's own revision, then rewrites the ignore rules. Calling it again refreshes and repairs.
	SvnGitMirrorResult OpenSvnGitMirror(const SvnGitMirrorScope&, const SvnGitMirrorRunner&);
	/// Explicit, one-way: imports the SVN revisions that changed the checkout's path since the last one checked, oldest
	/// first, staging only the paths SVN's summary of each revision names. Writes nothing to SVN; only the bridge, the upstream ref, the
	/// revision map, the state file and the ignore rules change.
	SvnGitMirrorResult PullSvnGitMirror(const SvnGitMirrorScope&, const SvnGitMirrorRunner&);

	/// Who started a Publish: the person from a control that shows the path and the commits, or an agent's request.
	enum class SvnGitMirrorRequester
	{
		Person,
		Agent,
	};

	struct SvnGitPublishApproval
	{
		SvnGitMirrorRequester requester = SvnGitMirrorRequester::Agent;
		/// The chat's permission level is YOLO, which has no checks (David, 2026-12-01).
		bool yolo = false;
		/// The hidden advanced setting `permission_remote_commits_without_approval`.
		bool remote_commit_override = false;
	};

	/// The remote-commit rule (permissions.md#remote-commits): every SVN commit and every `svn copy` an agent requests
	/// waits for the person below YOLO. The person's own Publish is itself the approval (interim reading for David).
	bool SvnGitPublishNeedsApproval(const SvnGitPublishApproval&);

	/// One change to SVN the person approves: the copy that creates a branch, or one commit.
	struct SvnGitPublishStep
	{
		bool copy = false;
		/// The SVN path written to.
		std::string svn_path;
		/// For a copy: the source path and revision.
		std::string from_path;
		long long from_revision = 0;
		/// The Git commit (for a copy, the one the branch starts from).
		std::string commit;
		/// The commit's full message, or the copy's message.
		std::string message;
	};

	struct SvnGitPublishRequest
	{
		/// A local branch of the mirror, such as a chat's branch.
		std::string branch;
		/// Empty: publish onto the workspace's own SVN path. Otherwise the repository-relative path of an SVN branch,
		/// created first with a server-side `svn copy` when the mirror does not have it yet.
		std::string new_svn_path;
		/// The copy's message; empty gives UAM's default.
		std::string copy_message;
		SvnGitPublishApproval approval;
		/// Asked before each step when SvnGitPublishNeedsApproval holds; false stops with nothing more written.
		std::function<bool(const SvnGitPublishStep&)> approve;
		/// The commit to publish up to (a commit id or a ref in the mirror); empty: `refs/heads/<branch>`.
		std::string source;
		/// When set, a chat's repository: its branch is first brought into the mirror as `source`, under the mirror's lock.
		std::filesystem::path source_repository;
		/// The approved identity: when set, the commits Publish would write must be exactly these, in order, onto exactly this
		/// SVN path, checked in the mirror under its lock before anything is written; otherwise `changed` is set.
		std::optional<std::vector<std::string>> expected_commits;
		std::optional<std::string> expected_svn_path;
		/// Publish only the first this many of `expected_commits` (an agent publishing in batches); 0 publishes them all.
		std::size_t publish_first = 0;
	};

	struct SvnGitPublishResult : SvnGitMirrorResult
	{
		/// Each published commit with its SVN revision, in order; kept when a later step stopped the publish.
		std::vector<std::pair<std::string, long long>> published;
		/// The revision of the copy that created the branch, when this call made one.
		long long copy_revision = 0;
		/// A chat publish found the branch's commits differ from the list that was shown; nothing was published.
		bool changed = false;
	};

	/// Publishes the branch's new commits as SVN revisions, one per commit, in order, with the original messages, after
	/// checking the whole branch first. Stops, and asks for a Pull, when SVN has newer revisions; a failure keeps every Git
	/// commit and resets the bridge. The person's checkout and the chat's branch are never changed.
	SvnGitPublishResult PublishSvnGitBranch(const SvnGitMirrorScope&, const SvnGitPublishRequest&, const SvnGitMirrorRunner&);

	// ----- Chats on the mirror (SVN through Git): each chat's own repository is a shared clone of the mirror, with the
	// mirror as its remote `svn` (`refs/remotes/svn/<path>` follows the upstream ref). Its worktree branch is the chat's.

	struct AppPathsForMirror
	{
		std::filesystem::path data_root;
	};

	struct SvnGitMirrorChatRepository : SvnGitMirrorResult
	{
		/// `refs/remotes/svn/<encoded path>`: where the chat sees pulled revisions and what its branch rebases onto.
		std::string upstream_remote_ref;
	};

	/// Opens the mirror of `scope.checkout` and creates `repository` (an empty or missing folder) as a shared clone of it:
	/// objects are borrowed, nothing is copied from the person's checkout, and the mirror's ignore rules apply. The chat's
	/// worktree then starts from `start_commit`, the checkout's own revision.
	SvnGitMirrorChatRepository CreateSvnGitMirrorChatRepository(const SvnGitMirrorScope&, const std::filesystem::path& repository, const SvnGitMirrorRunner&);
	/// The repository of a chat branched from the chat in `parent`, whose branch is `parent_branch`: another shared clone of
	/// the same mirror on the parent's SVN path, which also holds the parent's commit `checkpoint` to start from. Nothing is
	/// pulled, and SVN is only read (`svn info` of the checkout) for a parent that has no note of its path.
	SvnGitMirrorChatRepository BranchSvnGitMirrorChatRepository(const SvnGitMirrorScope&, const std::filesystem::path& parent, const std::string& parent_branch, const std::string& checkpoint,
	    const std::filesystem::path& repository, const SvnGitMirrorRunner&);
	/// The mirror a chat repository was cloned from, when it is one UAM owns under the data root; empty otherwise.
	std::filesystem::path SvnGitMirrorOfChatRepository(const AppPathsForMirror&, const std::filesystem::path& repository, const SvnGitMirrorRunner&);
	/// Whether SVN has, or may have, one of these commits of a mirror chat by the mirror's own records. The chat's references
	/// can lack such a commit: after someone else's newer revision until the next Pull, or when SVN stored it differently.
	bool SvnGitMirrorPublished(const AppPathsForMirror&, const std::filesystem::path& repository, const std::vector<std::string>& commits, const SvnGitMirrorRunner&);
	/// Fetches the mirror's upstream and start refs into the chat repository: remote-tracking refs, and the ignore rules of
	/// the chat's SVN path when it is known.
	bool RefreshSvnGitMirrorChatRepository(const std::filesystem::path& repository, const std::optional<std::string>& svn_path, const SvnGitMirrorRunner&, std::string& error);
	/// The chat repository's remote-tracking ref of the mirror's `upstream_ref`.
	std::string SvnGitMirrorRemoteRef(std::string_view upstream_ref);
	/// The same ref as `git rebase` takes it and messages name it: `svn/trunk`, `svn/branches/rel-1%2E0`; empty without one.
	std::string SvnGitMirrorUpstreamName(std::string_view upstream_ref);
	/// The repository a chat's worktree belongs to (the folder holding its common `.git`); empty when Git cannot say.
	std::filesystem::path SvnGitMirrorChatRepositoryOf(const std::filesystem::path& worktree, const SvnGitMirrorRunner&);

	struct SvnGitMirrorChatCommit
	{
		std::string commit, subject;
		std::vector<std::string> files;
	};

	struct SvnGitMirrorChatState : SvnGitMirrorResult
	{
		/// False (with `ok`) when the chat does not work through a mirror.
		bool mirror = false;
		std::string branch;
		/// The branch's commits not yet in SVN, oldest first: what Publish would write.
		std::vector<SvnGitMirrorChatCommit> commits;
		/// The branch does not contain the pulled upstream (it started from a newer checkout, or was rewritten): it must be
		/// rebased onto its upstream (SvnGitMirrorUpstreamName) before anything can be published, so no list is offered.
		bool rebase_required = false;
		/// With `rebase_required`, the command that moves only the chat's own commits onto the upstream, after a Pull.
		std::string rebase_command;
	};

	/// State, Pull and Publish of a chat stay on the SVN path the chat was made on, whatever its workspace's checkout has
	/// been switched to since. `branch` is the chat's.
	SvnGitMirrorChatState ReadSvnGitMirrorChatState(const SvnGitMirrorScope&, const std::filesystem::path& repository, const std::string& branch, const SvnGitMirrorRunner&);
	/// Pull, then the chat's remote-tracking refs follow; the chat's branch, worktree and files never change.
	SvnGitMirrorResult PullSvnGitMirrorChat(const SvnGitMirrorScope&, const std::filesystem::path& repository, const std::string& branch, const SvnGitMirrorRunner&);
	/// Publishes the chat branch's commits only when they are exactly `expected` (the list the person or the approval card
	/// saw, in order); otherwise `changed` is set and nothing is written.
	/// `expected` is the whole list that was shown; `request.publish_first` may limit the write to its first few.
	SvnGitPublishResult PublishSvnGitMirrorChat(const SvnGitMirrorScope&, const std::filesystem::path& repository, const std::string& chat_id,
	    const std::string& branch, const std::vector<std::string>& expected, const std::string& expected_svn_path, SvnGitPublishRequest request, const SvnGitMirrorRunner&);

	/// Contracts expanded keywords as the mirror stores them, for a file whose `svn:keywords` value is `keywords`. False,
	/// with `text` unchanged, when one is a keyword UAM does not know.
	bool ContractSvnKeywords(std::string& text, const std::string& keywords);
	/// One SVN ignore pattern as a Git exclude line (design note "Ignore rules"); empty when SVN could never match it.
	/// `recursive` is for svn:global-ignores and the client list; `folder` is relative to the mirrored path.
	std::string SvnIgnorePatternToGitExclude(std::string_view folder, std::string_view pattern, bool recursive);
	/// Where UAM lists exceptions to SVN's ignore rules in a chat repository's exclude file, see ShowNewFilesOnlyGitIgnores.
	inline constexpr std::string_view kSvnExceptionsHeading = "# Written by UAM: SVN's rules above do not cover these, because SVN tells upper and lower case apart.";
	inline constexpr std::string_view kSvnExceptionsEnd = "# End of UAM's list. Rules below it are yours.";
	/// SVN's ignore rules for a chat repository, with the still empty list below them. Rules that have it stay as they are.
	inline std::string WithSvnExceptionList(std::string rules)
	{
		if (rules.find(kSvnExceptionsHeading) != std::string::npos) return rules;
		if (!rules.empty() && !rules.ends_with('\n')) rules += '\n';
		return std::move(rules.append(kSvnExceptionsHeading).append("\n").append(kSvnExceptionsEnd).append("\n"));
	}
	/// svn:ignore, svn:global-ignores (own and inherited) and the client's list for a whole working copy, as Git exclude lines.
	/// `propget` runs svn with those arguments in `working_copy` and returns its XML, empty when no path has the property.
	std::vector<std::string> SvnIgnoreRulesAsGitExcludes(const std::filesystem::path& working_copy, const std::filesystem::path& svn_config,
	    const std::function<std::string(std::vector<std::string>)>& propget);
	/// `prefix` plus the SVN path with every segment percent-encoded, so any SVN folder name is a valid ref name. Git cannot
	/// hold both `trunk` and `trunk/sub`: with `apart` each folder ends, and the last name starts, with an encoded slash
	/// (`trunk%2F/%2Fsub`), which never makes one path's ref a folder of another's.
	std::string SvnPathToGitRef(std::string_view prefix, std::string_view svn_path, bool apart = false);
	/// `<data_root>/svn-mirrors/<hash>`; the URL's scheme and host are compared without regard to case.
	std::filesystem::path SvnGitMirrorDirectory(const std::filesystem::path& data_root, std::string_view root_url, std::string_view uuid);
}
