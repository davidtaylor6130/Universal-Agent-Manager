#pragma once

#include "app/git_worktree_service.h"

#include <array>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <stop_token>
#include <vector>
#include <string>
#include <unordered_set>

namespace uam
{
	enum class WorktreeCleanupAnswer { Told, Keep, Remove, SaveChanges, Restore };

	/// Discovers old orphan worktrees off-thread, then acquires the UI-owned mutation gate before fresh removal checks.
	/// An unused worktree that holds work is never queued for removal: it becomes a question in AppState.
	class WorktreeRetentionService
	{
		struct Snapshot;

	  public:
		~WorktreeRetentionService();
		/// True when the questions or the saved copies changed.
		bool Poll(AppState& app, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
		void Stop();
		bool Pending() const { return m_worker.valid() || !m_candidates.empty(); }
		bool WorkerPending() const { return m_worker.valid(); }

		/// One answer on its way: Begin and Finish run on the app thread, Run on a worker.
		struct AnswerTask
		{
			WorktreeCleanupAnswer answer = WorktreeCleanupAnswer::Keep;
			std::vector<WorktreeCleanupQuestion> questions;
			/// The chats working in the folder; the caller fences them until Finish.
			std::vector<std::string> chat_ids;
			/// Set when removing means discarding this chat's worktree, which the caller runs with the chat's own operation.
			std::string discard_chat_id;
			std::optional<SavedWorktreeChanges> saved;
			std::shared_ptr<const Snapshot> snapshot;
			std::shared_ptr<WorkspaceLeaseGate::Lease> lease;
			/// Moved aside by Run and still to be deleted with FinishWorktreeTombstone, which no chat has to wait for.
			std::filesystem::path tombstone;
		};
		/// Told without an id covers every current question. Null, with the reason, when the answer cannot be carried out now.
		static std::shared_ptr<AnswerTask> Begin(AppState& app, WorktreeCleanupAnswer answer, const std::string& id, const std::string& state, std::string& error);
		static std::shared_ptr<AnswerTask> BeginRestore(AppState& app, const ChatSession& chat, std::string& error);
		static bool Run(AnswerTask& task, std::string& error, const GitWorktreeService& worktrees = GitWorktreeService(), std::stop_token stop = {});
		/// For a discard: whether the worktree still is what the person was shown.
		static bool StillAsShown(const AnswerTask& task);
		static void Finish(AppState& app, const AnswerTask& task, bool done);
		static bool RefreshSavedWorktrees(AppState& app);
		/// Brings who works in each asked-about worktree in line with the chats that exist now. True when a question changed.
		static bool RefreshQuestionChats(AppState& app);

	  private:
		struct ChatWorktree
		{
			std::string chat_id;
			std::filesystem::path folder;
			/// False for a chat that only works there, such as a side chat.
			bool owns = false;
		};
		struct Snapshot
		{
			std::filesystem::path data_root;
			int retention_days = 14;
			std::vector<std::filesystem::path> protected_paths;
			/// Local folders of chats with no running provider or terminal. The person can be asked about these.
			std::vector<ChatWorktree> chat_worktrees;
			std::vector<std::filesystem::path> running_folders;
			std::vector<std::filesystem::path> workspace_folders;
			std::vector<std::string> agent_transcript_ids;
			std::unordered_set<std::string> known_chat_ids;
			/// `managed-repository-<id hash>` names of every known, stored or transcript chat: their snapshots are never removed.
			std::unordered_set<std::string> protected_snapshot_names;
		};
		struct Candidate
		{
			std::filesystem::path source;
			GitWorktreeRetentionCandidate worktree;
			/// The candidate is a plain-folder snapshot repository itself rather than a linked worktree.
			bool managed_snapshot = false;
		};
		struct Result
		{
			std::vector<Candidate> candidates;
			std::vector<WorktreeCleanupQuestion> questions;
			bool discovered = false;
			bool removed = false;
		};
		static bool Capture(const AppState& app, Snapshot& snapshot);
		static bool ProtectStoredWorkspaces(const Snapshot& snapshot, std::vector<std::filesystem::path>& protected_paths,
		    std::unordered_set<std::string>& protected_snapshot_names, std::stop_token stop);
		/// Removes port patches older than the retention period from `worktrees/patches`; returns how many were removed.
		static std::size_t PrunePortPatches(const Snapshot& snapshot, std::stop_token stop);
		/// Protected paths that are more than an idle chat working in `folder` itself; those chats are who is asked.
		static std::vector<std::filesystem::path> OtherProtectedPaths(const Snapshot& snapshot, const std::vector<std::filesystem::path>& protected_paths, const std::filesystem::path& folder);
		static bool ProtectProcessWorkspace(const std::filesystem::path& data_root, std::vector<std::filesystem::path>& protected_paths);
		static Result Discover(const Snapshot& snapshot, std::stop_token stop);
		std::future<Result> m_worker;
		std::vector<Candidate> m_candidates;
		std::stop_source m_stop;
		std::stop_source m_policyStop;
		std::filesystem::path m_policyRoot;
		int m_policyDays = 14;
		bool m_policyEnabled = true;
		bool m_policyGitEnabled = true;
		std::uint64_t m_policyRevision = 0;
		std::uint64_t m_workerRevision = 0;
		std::uint64_t m_workerAnswers = 0;
		bool m_removing = false;
		std::size_t m_chatCount = 0;
		std::chrono::steady_clock::time_point m_nextScan = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		// Capture walks every chat on the UI thread. A refused one (an orphaned session, a live import) is not
		// repeated on every poll: it waits until the counts it checks change or the retry interval ends.
		std::chrono::steady_clock::time_point m_nextCapture{};
		std::array<std::size_t, 5> m_refusedCaptureShape{};
	};
}
