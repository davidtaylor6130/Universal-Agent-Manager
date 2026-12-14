#pragma once

#include "app/decision_service.h"
#include "common/models/app_models.h"
#include "common/state/app_state.h"
#include "app/vcs_commit_service.h"

#include <optional>
#include <tuple>
#include <string>
#include <string_view>
#include <vector>

namespace uam
{

/// <summary>
/// Service for managing thread-level goals (Codex /goal equivalent).
/// Goals persist across turns and drive the agent toward an objective.
/// </summary>
class GoalService
{
  public:
	struct ReviewDecision
	{
		std::string decision;
		/// Set by the caller from DecisionService once the reply is validated; parsing alone proves nothing.
		DecisionAttribution attribution = DecisionAttribution::Fallback();
		std::string reason;
		std::string next_prompt;
		std::string blocker_kind;
		std::vector<std::string> evidence;
		bool has_progress_update = false;
		std::vector<std::string> completed_items;
		std::vector<std::string> remaining_items;
		std::string current_step;
		std::string last_verification;
	};

	/// <summary>
	/// Create a new goal for a chat session.
	/// Returns true on success, false if chat not found.
	/// </summary>
	static bool CreateGoal(AppState& app, const std::string& chat_id, const std::string& objective,
	                       int64_t token_budget, std::string* created_goal_id = nullptr,
	                       std::string execution_owner = "uam", std::string provider_command = "",
	                       std::string creator = "user", std::string creator_provider_id = {},
	                       std::string creator_agent_id = {}, std::string creator_run_id = {},
	                       std::string creator_request_key_hash = {});
	static bool IsProviderManaged(const Goal& goal);
	/// <summary>The stricter of the goal's own ceiling and the Settings cap.</summary>
	static int IterationLimit(const Goal& goal, AppSettings settings);
	/// <summary>IterationLimit, also bounded by the automation cap of the chat that owns the goal, so a goal saved without its own ceiling still stops there.</summary>
	static int IterationLimit(const ChatSession* owner, const Goal& goal, AppSettings settings);
	/// <summary>The Git policy stated to the agent in every goal of an automation chat; anything but "pr" gets the stricter commit-only text.</summary>
	static std::string AutomationGitPolicy(std::string_view git_permission);
	static std::string WorkerModelId(const ChatSession& chat, const Goal& goal);
	/// <summary>The goal's reviewer model (provider "Goal reviewer model"), else the chat model; a model the session
	/// does not offer falls back to the chat model rather than failing the review.</summary>
	static std::string ReviewerModelId(const ChatSession& chat, const Goal& goal, const AcpSessionState* session = nullptr);
	/// <summary>The reviewer model a goal captures when neither the chat nor the provider default names one: the provider's
	/// cheap side-worker model, else the worker model. Small-model chats keep the worker model.</summary>
	static std::string DefaultReviewerModelId(const ChatSession& chat, const std::string& worker_model_id);
	static std::size_t PauseActiveGoalsAfterRestart(AppState& app,
	                                                std::size_t* failed_out = nullptr);
	static bool CancelGoalWork(AppState& app, const std::string& chat_id,
	                           const std::string& goal_id, std::string* error_out = nullptr,
	                           bool* work_changed_out = nullptr);

	/// <summary>
	/// Transition a goal to a new status (complete, blocked).
	/// Returns true on success.
	/// </summary>
	static bool UpdateGoalStatus(AppState& app, const std::string& chat_id, const std::string& goal_id, GoalStatus status, bool user_action = false, bool defer_native_stop = false);
	static bool UpdateGoalObjective(AppState& app, const std::string& chat_id,
	                                const std::string& goal_id, const std::string& objective,
	                                std::string* error_out = nullptr);

	/// <summary>
	/// Set the active goal for a chat session. Only one active goal per chat.
	/// </summary>
	static bool SetActiveGoal(AppState& app, const std::string& chat_id, const std::string& goal_id,
	                          std::string* error_out = nullptr,
	                          bool* work_changed_out = nullptr, bool defer_native_stop = false);

	/// <summary>
	/// Clear the active goal for a chat session.
	/// </summary>
	static bool ClearActiveGoal(AppState& app, const std::string& chat_id, bool user_action = false, bool defer_native_stop = false);

	/// <summary>
	/// Find the active goal for a chat, or nullptr if none.
	/// </summary>
	static Goal* FindActiveGoal(AppState& app, const std::string& chat_id);
	static const Goal* FindActiveGoal(const AppState& app, const std::string& chat_id);
	static const Goal* FindActiveOrLatestTerminalGoal(const AppState& app, const std::string& chat_id);

	/// <summary>
	/// Find a goal by its ID within a chat, or nullptr if not found.
	/// </summary>
	static Goal* FindGoalById(AppState& app, const std::string& chat_id, const std::string& goal_id);
	static const Goal* FindGoalById(const AppState& app, const std::string& chat_id, const std::string& goal_id);
	enum class GoalRemovalStage { Normal, PrepareOnly, AfterReceipt };
	/// Metadata captured before removal; an absent goal alone never authorizes cancellation.
	struct GoalRemovalPreparation
	{
		struct RunOwner { std::string id, created_at, definition_hash; };
		std::string chat_id;
		Goal goal;
		std::shared_ptr<const std::uint8_t> parent_incarnation;
		std::string prepared_revision;
		std::vector<RunOwner> managed_roots;
		std::optional<AcpSessionState::CodexGoalOwner> native_owner;
		std::string native_process_label;
		std::int64_t native_created_at = 0;
	};
	/// <summary>
	/// Remove a goal from a chat session. Returns true on success.
	/// </summary>
	static bool RemoveGoal(AppState& app, const std::string& chat_id, const std::string& goal_id,
	                       std::string* error_out = nullptr, bool* work_changed_out = nullptr, GoalRemovalStage stage = GoalRemovalStage::Normal,
	                       GoalRemovalPreparation* preparation = nullptr, std::function<bool()> admitted_owner = {});

	/// <summary>
	/// Record that the provider completed a turn while working on this goal.
	/// Adds nonnegative usage without overflow and holds the goal at its token budget.
	/// </summary>
	static void RecordTurnCompletion(AppState& app, const std::string& chat_id,
	                                 const std::string& goal_id, int64_t tokens_used);

	/// <summary>
	/// Record a blocker for the goal. After >= 3 consecutive turns at the same
	/// blocker, the goal is auto-marked as blocked (per Codex behavior).
	/// Every caller states who decided: see kDecisionSource* in app_models.h.
	/// A source naming a model is recorded as fallback: only a DecisionAttribution from DecisionService can name one.
	/// </summary>
	static void RecordBlocker(AppState& app, const std::string& chat_id,
	                          const std::string& goal_id, const std::string& blocker,
	                          const std::string& decision_source, const std::string& blocker_kind = {});
	/// <summary>Record a blocker decided through the decision interface, with its backend.</summary>
	static void RecordBlocker(AppState& app, const std::string& chat_id,
	                          const std::string& goal_id, const std::string& blocker,
	                          const DecisionAttribution& attribution, const std::string& blocker_kind = {});
	/// <summary>Save who made the goal's latest automatic decision: its source string and, for a model, the backend.</summary>
	static void RecordDecision(Goal& goal, const DecisionAttribution& attribution);
	/// <summary>The user replaced the automatic verdict (Mark complete, marking blocked, Restart): no source, no backend.</summary>
	static void ClearDecision(Goal& goal);
	/// <summary>The goal review as a Choice: continue, blocked or complete.</summary>
	static DecisionRequest ReviewDecisionRequest();

	/// <summary>
	/// Build the continuation prompt text to inject before the next provider turn.
	/// Returns empty string if no objective; omit its text when the user message already supplies it.
	/// </summary>
	static std::string BuildContinuationPrompt(const Goal& goal, int64_t tokens_used, int64_t token_budget,
	                                           bool small_model_mode = false, const std::string& next_step = "", bool include_objective = true);
	static std::string BuildReadOnlyTerminalPrompt(const Goal& goal);
	/// <summary>`workspace_vcs` is the system the reviewer's workspace uses and selects the read commands it is given;
	/// empty (an SSH workspace, or none detected) lists the Git and SVN reads both. There is no default: every caller
	/// passes the system it detected, so an SVN working copy is never handed Git's reads.</summary>
	static std::string BuildReviewPrompt(const Goal& goal, const std::string& recent_user_prompt,
	                                     const std::string& recent_assistant_text, int repeated_output_count,
	                                     bool small_model_mode, const std::string& workspace_changes,
	                                     std::optional<VcsType> workspace_vcs);
	/// <summary>A capped `status path +added -deleted` list of changed files for the reviewer; empty when there are none.</summary>
	static std::string SummarizeWorkspaceChanges(const std::vector<std::tuple<std::string, std::string, int, int>>& files);
	/// <summary>`goal` (when given) rejects a complete decision that omits progress while the goal still lists
	/// remaining steps; a complete decision whose own progressUpdate lists remaining steps is always rejected.</summary>
	static std::optional<ReviewDecision> ParseReviewDecision(const std::string& text, const Goal* goal = nullptr);
	/// <summary>Review prompts keep only the end of the worker and user text; the reviewer reads the workspace itself.</summary>
	static constexpr std::size_t kMaxReviewAssistantChars = 8000;
	static constexpr std::size_t kMaxReviewUserChars = 4000;
	/// <summary>The blocked-review kinds the reviewer may name; only "transient" keeps the goal running.</summary>
	static constexpr std::string_view kReviewBlockerKindsText =
	    "blockerKind is one of: transient (tool or command refusals, network failures, timeouts, flaky dependencies or tests; "
	    "the goal keeps going), user_input (needs a decision or information from the user), user_permission_approval "
	    "(needs the user to grant access), external (an outside system or account must change first). "
	    "Use transient whenever retrying or another approach could succeed.";

	/// <summary>
	/// Generate a unique goal ID.
	/// </summary>
	static std::string GenerateGoalId();
};

} // namespace uam
