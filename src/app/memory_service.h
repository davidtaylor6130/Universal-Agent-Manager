#pragma once

#include "common/state/app_state.h"

#include <filesystem>
#include <map>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

class MemoryService
{
  public:
	struct ManualScanCandidate
	{
		std::string chat_id;
		std::string title;
		std::string folder_id;
		std::string folder_title;
		std::string provider_id;
		int message_count = 0;
		bool memory_enabled = true;
		std::string memory_last_processed_at;
		bool already_fully_processed = false;
		std::string memory_level = "strict";
	};

	static std::filesystem::path GlobalMemoryRoot(const std::filesystem::path& data_root);
	static std::filesystem::path LocalMemoryRoot(const std::filesystem::path& workspace_root);
	static std::filesystem::path CategoryPath(const std::filesystem::path& root, const std::string& category);
	static bool EnsureMemoryLayout(const std::filesystem::path& root);
	static std::string BuildRecallPreface(const uam::AppState& app, const ChatSession& chat, const std::string& prompt, std::stop_token stop_token = {});

	/// <summary>One memory root recall reads: `global` (this computer's) or `workspace` (the chat's effective workspace).</summary>
	struct RecallRoot
	{
		std::string scope;
		std::filesystem::path root;
	};
	/// <summary>One recalled memory: its bounded fact preview, never the whole file, with the scope it came from.</summary>
	struct RecallMatch
	{
		std::string scope;
		std::string text;
		int score = 0;
	};
	/// <summary>The roots recall reads for this chat: global, then its workspace when it has one. Empty, with a reason,
	/// when memory is off for the chat or the chat runs on an SSH host, exactly where recall reads nothing.</summary>
	static std::vector<RecallRoot> RecallRoots(const uam::AppState& app, const ChatSession& chat, std::string* unavailable_reason = nullptr);
	/// <summary>Recall's ranking over the given roots: only memories sharing a word with `query`, best first, then by
	/// text, each text once (case-insensitive). Reads files only, so it may run off the app thread.</summary>
	static std::vector<RecallMatch> RankRecall(const std::vector<RecallRoot>& roots, std::string_view query, std::stop_token stop_token = {});
	/// <summary>Words recall matches on: lower-case ASCII letters and digits, at least three long, minus common request words.</summary>
	static std::set<std::string> RecallTerms(std::string_view text);
	/// <summary>How many of `terms` appear as whole words in `preview`.</summary>
	static int RecallScore(const std::string& preview, const std::set<std::string>& terms);
	/// <summary>Stages scoped memory detail files without changing the caller's resources on failure.</summary>
	static bool BuildRecallResources(const std::filesystem::path& data_root, const AppSettings& settings, const ChatSession& chat, const std::filesystem::path& workspace, std::map<std::string, std::string>& files, std::string& error);
	static bool ApplyWorkerOutput(uam::AppState& app, ChatSession& chat, const std::filesystem::path& workspace_root, const std::string& output, int processed_message_count = -1, std::string* error_out = nullptr, bool refresh_counts_async = false);
	/// <summary>Reads memory metadata and syncs private temporary entries without replacing saved memories.</summary>
	static std::shared_ptr<PreparedMemoryOutput> PrepareWorkerOutput(const std::filesystem::path& data_root, const ChatSession& chat, const std::filesystem::path& workspace_root, const std::string& output, int processed_message_count, std::string* error_out = nullptr, std::stop_token stop_token = {});
	/// <summary>Publishes prepared entries only while their chat, scope and saved category revisions still match.</summary>
	static bool PublishPreparedWorkerOutput(uam::AppState& app, ChatSession& chat, const std::filesystem::path& workspace_root, const std::shared_ptr<PreparedMemoryOutput>& prepared, std::string* error_out = nullptr, bool refresh_counts_async = false);
	static uam::MemoryActivityState BuildMemoryActivity(const uam::AppState& app);
	static void RefreshMemoryActivity(uam::AppState& app);
	static void RefreshMemoryActivityAsync(uam::AppState& app);
	static bool PollMemoryActivity(uam::AppState& app);
	static std::string BuildWorkerCommandForTests(const ProviderProfile& profile, const AppSettings& settings, const std::string& prompt, const std::string& model_id);
	static std::string BuildWorkerPromptForTests(const ChatSession& chat, int start_message_index = -1);
	/// <summary>Test-only fault injection called inside memory worker threads at "history" (saved-history read) and "output" (after the worker process returns); nullptr disables it.</summary>
	static void SetWorkerFaultForTests(void (*fault)(std::string_view stage));
	static void SetWorkerBackoffForTests(uam::AppState& app, const ChatSession& chat, double retry_not_before);
	/// <summary>Test hook: waits for a running activity refresh, which reads memory files on a detached worker (#1213).</summary>
	static void WaitForActivityRefreshForTests(uam::AppState& app);
	/// <summary>Captures extraction text from the requested scan start while retaining message positions and excluding unused payloads. Zero captures all text; negative uses the automatic overlap.</summary>
	static ChatSession CaptureWorkerInput(const ChatSession& chat, int start_message_index = 0);
	static std::vector<ManualScanCandidate> ListManualScanCandidates(const uam::AppState& app);
	static bool QueueManualScan(uam::AppState& app, const std::vector<std::string>& chat_ids, int* queued_count_out = nullptr, std::string* error_out = nullptr);
	/// <summary>Settles finished memory workers and starts queued ones. Looking through every chat for one whose idle delay has passed can be left out: that delay is counted in seconds.</summary>
	static bool ProcessDueMemoryWork(uam::AppState& app, bool look_for_idle_chats = true);
	static void StopMemoryTasks(uam::AppState& app);
};
