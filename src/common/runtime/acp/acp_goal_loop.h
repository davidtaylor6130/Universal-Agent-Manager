#pragma once

#include "cef/cef_includes.h"
#include "common/state/app_state.h"

#include <string_view>

namespace uam::acp_detail
{

/// Separates CEF metadata preparation from execution after an owned FULL receipt.
enum class GoalResumeStage { Normal, PrepareOnly, AfterReceipt };
bool ResumeGoal(AppState& app, const std::string& chat_id, const std::string& goal_id, std::string* error_out = nullptr, bool restart = false, bool user_action = false, bool replace_native = false, GoalResumeStage stage = GoalResumeStage::Normal, std::function<bool()> admitted_owner = {}, std::function<bool()> continuation_owned = {},
    std::function<void(bool, std::string)> completion = {});
/// Work an idle session still owns: live background tasks or a turn the provider started by itself. A goal review or a fresh
/// worker continuation ends the provider process, and this work with it, so both wait until it is done.
bool GoalBackgroundWorkIsLive(const AcpSessionState& session);
/// Whether continuing this goal in the session has to wait for its current turn or, for a UAM-managed goal, its background work.
bool GoalContinuationMustWait(const AcpSessionState& session, const Goal& goal);
/// Starts the review a finished worker turn left waiting, once its background work is done.
bool RunWaitingGoalReviewIfReady(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser, double now_seconds);
bool HandleGoalReviewCompletion(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser);
void ScheduleGoalReviewAfterSuccessfulTurn(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser);
void CompletePromptTurnAndHandleGoalLoop(AppState& app, AcpSessionState& session, ChatSession& chat, std::string_view lifecycle_state, CefRefPtr<CefBrowser> browser, bool continue_goal_loop = true);
/// Records the current runtime's elapsed turn time once, before completion or cancellation resets it.
bool RecordAcpTurnDuration(AcpSessionState& session, ChatSession& chat);
/// <summary>Drop the active goal's recorded usage-limit wait once the reset has passed or the provider answers again.</summary>
void ClearGoalLimitWait(AppState& app, const ChatSession& chat);
bool ResumeStalledGoalLoopIfNeeded(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser, double now_seconds);
bool PollTurnCheckpointTasks(AppState& app, CefRefPtr<CefBrowser> browser);
bool PollPendingGoalIterations(AppState& app);
void CancelTurnCheckpointTasksForChat(AppState& app, std::string_view chat_id);
void StopTurnCheckpointTasks(AppState& app);

} // namespace uam::acp_detail
