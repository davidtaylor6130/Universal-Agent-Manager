#pragma once

#include "common/models/app_models.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace uam::io
{
	enum class AtomicWriteStage;
}

namespace uam
{
	struct AgentRunLoadResult
	{
		std::vector<AgentRun> runs;
		std::vector<std::string> errors;
		/// Startup loader only: recognizable v2 records, read but left unchanged and never admitted for execution.
		std::vector<AgentRun> inert_managed;
		/// Readable records whose parent is no longer in runs: its record is gone, or is inert at startup. Never admitted
		/// for execution, but they still protect a recorded parent, name their chats and expire like other finished runs.
		std::vector<AgentRun> orphans;
	};

	/// Applies a filter that also drops the children of what it drops. An orphan's parent can be among the inert records, so both are
	/// filtered as one family and then put back in their own lists.
	template <typename Filter>
	void FilterInertAndOrphans(AgentRunLoadResult& result, Filter filter)
	{
		std::unordered_set<std::string> orphan_ids;
		for (AgentRun& run : result.orphans)
		{
			orphan_ids.insert(run.id);
			result.inert_managed.push_back(std::move(run));
		}
		filter(result.inert_managed);
		const auto first = std::stable_partition(result.inert_managed.begin(), result.inert_managed.end(), [&](const AgentRun& run) { return !orphan_ids.contains(run.id); });
		result.orphans.assign(std::make_move_iterator(first), std::make_move_iterator(result.inert_managed.end()));
		result.inert_managed.erase(first, result.inert_managed.end());
	}

	struct PreparedAgentRunSave;

	enum class AgentRunPublishState
	{
		Rejected, Committed, Uncertain
	};

	struct AgentRunPublishResult
	{
		AgentRunPublishState state = AgentRunPublishState::Rejected;
		std::string error;
	};

	class AgentRunLedger
	{
	  public:
		static std::string NewRunId();
		static bool Save(const std::filesystem::path& data_root, const AgentRun& run,
		                 std::string* error_out = nullptr);
		/// Inert initial creation only; requires absent primary and backup, never restore or adoption.
		static std::shared_ptr<PreparedAgentRunSave> PrepareInitialSave(
		    const std::filesystem::path& data_root, const AgentRun& candidate,
		    std::string* error_out = nullptr);
		/// Conditional persistence only; does not admit execution.
		static std::shared_ptr<PreparedAgentRunSave> PrepareSave(
		    const std::filesystem::path& data_root, const AgentRun& expected,
		    const AgentRun& candidate, std::string* error_out = nullptr);
		static AgentRunPublishResult PublishPreparedSave(
		    const std::shared_ptr<PreparedAgentRunSave>& prepared,
		    const std::function<bool()>& still_owned);
		/// Per-call deterministic IO-stage faults; no global hook or callback reentrancy.
		static AgentRunPublishResult PublishPreparedSave(
		    const std::shared_ptr<PreparedAgentRunSave>& prepared,
		    const std::function<bool()>& still_owned,
		    const std::function<bool(io::AtomicWriteStage)>& stage_hook_for_tests);
		/// Startup/recovery loader: v1 backup recovery only; recognizable v2 records stay inert on disk.
		static AgentRunLoadResult LoadAll(const std::filesystem::path& data_root);
		/// Primary-only read: validates v1/v2 for inspection, without execution authority or writes.
		/// The optional per-call observer is for deterministic concurrent-read regression fixtures.
		static AgentRunLoadResult LoadAllReadOnly(const std::filesystem::path& data_root,
		    const std::function<void(const std::filesystem::path&)>& after_primary_size_for_tests = {});
		/// Port back and Discard only. Durably and permanently ends native follow-up for one saved managed record that
		/// still satisfies `matches`; nothing else in the record changes. An already retired record is Committed unchanged.
		static AgentRunPublishResult RetireManagedFollowup(const std::filesystem::path& data_root, const std::string& run_id,
		    const std::function<bool(const AgentRun&)>& matches, AgentRun* committed_out = nullptr);
		/// D19 tighten-only: durably narrows one finished managed record that still satisfies `matches` to read access
		/// and a Plan execution binding; nothing else changes. An already narrowed record is Committed unchanged.
		static AgentRunPublishResult NarrowManagedRunToPlan(const std::filesystem::path& data_root, const std::string& run_id,
		    const std::function<bool(const AgentRun&)>& matches, AgentRun* committed_out = nullptr);
		static bool MarkNonterminalInterrupted(const std::filesystem::path& data_root,
		                                       std::vector<AgentRun>* runs,
		                                       std::string_view diagnostic_code,
		                                       std::vector<std::string>* errors = nullptr);
		/// Startup only. Deletes terminal records and their backups last written more than 90 days ago, or beyond the
		/// newest 5,000 terminal records. A record that a kept record names as its parent is kept. Returns the count removed.
		static std::size_t PruneExpired(const std::filesystem::path& data_root, AgentRunLoadResult& loaded,
		                                std::vector<std::string>* errors = nullptr);
		/// Startup only. Conditionally publishes "interrupted" for v2 records a previous process left queued or running;
		/// it never relaunches them or grants execution authority. Returns the terminal records, last written within
		/// seven days before this call, whose result card is still owed to the parent chat.
		static std::vector<AgentRun> InterruptManagedRecords(const std::filesystem::path& data_root, std::vector<AgentRun> records,
		                                                     std::string_view diagnostic_code, std::vector<std::string>* errors = nullptr);
	  private:
		static AgentRunLoadResult LoadAllImpl(const std::filesystem::path& data_root, bool recover,
		    const std::function<void(const std::filesystem::path&)>& after_primary_size_for_tests);
	};
} // namespace uam
