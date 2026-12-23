#pragma once

#include "common/state/app_state.h"

#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace uam
{
	class ComputerUseService
	{
	  public:
		static bool ResetControlsForStartup(AppState& app);
		static bool Poll(AppState& app, std::string_view chat_id = {});
		/// <summary>Scans control files off-thread and adopts only unchanged chat/control identities.</summary>
		bool PollInBackground(AppState& app);
		/// <summary>Whether a background scan is running or waiting to be adopted.</summary>
		bool ScanPendingForTests() const { return m_scan.valid(); }
		/// <summary>Chats copied into the most recent background scan.</summary>
		std::size_t LastScanChatCountForTests() const { return m_lastScanChatCount; }
		static bool SetControlState(AppState& app, const std::string& chat_id, std::string_view state,
		    std::string* error = nullptr);
		/// A new user message also lets the agent ask again about apps denied for the last one; an automatic turn does not.
		static bool PersistTrustedTask(AppState& app, const std::string& chat_id,
		    std::string_view prompt, std::string* error = nullptr, bool new_message = true);
		/// <summary>Saves the user's answer to the chat's open app request. Allow lasts until Computer Use is stopped,
		/// Deny until the user's next message.</summary>
		static bool AnswerApplicationRequest(AppState& app, const std::string& chat_id, std::string_view request_id,
		    bool allow, std::string* error = nullptr);
		/// <summary>Lets the agent ask again about apps the user denied, because the user has sent another message.</summary>
		static bool ForgetDeniedApplications(const AppState& app, const std::string& chat_id);
		/// <summary>Drops the chat's open app request, so its card goes and the waiting tool call returns.</summary>
		static void WithdrawApplicationRequest(AppState& app, const std::string& chat_id);
	  private:
		struct Scan;
		std::future<std::shared_ptr<Scan>> m_scan;
		std::shared_ptr<Scan> m_retiredScan;
		double m_nextScanTime = 0.0;
		// Session folders the last finished scan found under its data root. Until one has, every chat is scanned.
		std::optional<std::unordered_set<std::string>> m_sessionIds;
		std::filesystem::path m_sessionIdsRoot;
		std::size_t m_lastScanChatCount = 0;
	};
} // namespace uam
