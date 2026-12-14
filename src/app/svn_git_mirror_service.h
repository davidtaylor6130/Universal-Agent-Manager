#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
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
		/// Stops the action between and during reads, checkouts and updates; the next action cleans the bridge up.
		std::stop_token stop;
		/// A checkout or update that writes nothing for this long is stopped (a server that stopped answering).
		int inactivity_timeout_ms = 10 * 60 * 1000;
	};

	struct SvnGitMirrorResult
	{
		bool ok = false;
		/// One plain line for the person when `ok` is false.
		std::string error;
		/// When `ok` is false, the step that refused and the tool's first line, for the diagnostic log only.
		std::string diagnostic;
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
	};

	struct SvnGitPublishResult : SvnGitMirrorResult
	{
		/// Each published commit with its SVN revision, in order; kept when a later step stopped the publish.
		std::vector<std::pair<std::string, long long>> published;
		/// The revision of the copy that created the branch, when this call made one.
		long long copy_revision = 0;
	};

	/// Publishes the branch's new commits as SVN revisions, one per commit, in order, with the original messages, after
	/// checking the whole branch first. Stops, and asks for a Pull, when SVN has newer revisions; a failure keeps every Git
	/// commit and resets the bridge. The person's checkout and the chat's branch are never changed.
	SvnGitPublishResult PublishSvnGitBranch(const SvnGitMirrorScope&, const SvnGitPublishRequest&, const SvnGitMirrorRunner&);

	/// One SVN ignore pattern as a Git exclude line (design note "Ignore rules"); empty when SVN could never match it.
	/// `recursive` is for svn:global-ignores and the client list; `folder` is relative to the mirrored path.
	std::string SvnIgnorePatternToGitExclude(std::string_view folder, std::string_view pattern, bool recursive);
	/// `prefix` plus the SVN path with every segment percent-encoded, so any SVN folder name is a valid ref name.
	std::string SvnPathToGitRef(std::string_view prefix, std::string_view svn_path);
	/// `<data_root>/svn-mirrors/<hash>`; the URL's scheme and host are compared without regard to case.
	std::filesystem::path SvnGitMirrorDirectory(const std::filesystem::path& data_root, std::string_view root_url, std::string_view uuid);
}
