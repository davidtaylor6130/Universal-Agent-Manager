#include "common/runtime/acp/acp_goal_loop.h"
#include "common/provider/provider_ids.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/utils/diagnostic_log.h"
#include "common/runtime/acp/acp_session_runtime.h"

#include "app/chat_domain_service.h"
#include "app/git_worktree_service.h"
#include "app/vcs_commit_service.h"
#include "app/worktree_launch_preparation_service.h"
#include "cef/cef_push.h"
#include "common/chat/chat_repository.h"
#include "common/config/provider_chat_defaults.h"
#include "common/paths/workspace_root.h"
#include "common/config/settings_normalization.h"

namespace uam::acp_detail
{
	namespace
	{
		struct TurnCheckpointSnapshotInputs
		{
			std::filesystem::path data_root;
			AppSettings settings;
			std::vector<ChatFolder> folders;
			std::vector<ProviderProfile> provider_profiles;
			std::unordered_map<std::string, CliProviderVersionState> provider_versions;
			ChatSession chat;
		};

		TurnCheckpointSnapshotInputs CaptureTurnCheckpointSnapshot(const AppState& app, const ChatSession& chat)
		{
			return {app.data_root, app.settings, app.folders, app.provider_profiles, app.runtime_cli_versions_by_provider_id, chat};
		}

		AppState BuildTurnCheckpointSnapshot(TurnCheckpointSnapshotInputs inputs)
		{
			AppState snapshot;
			snapshot.data_root = std::move(inputs.data_root);
			snapshot.settings = std::move(inputs.settings);
			snapshot.folders = std::move(inputs.folders);
			snapshot.provider_profiles = std::move(inputs.provider_profiles);
			snapshot.runtime_cli_versions_by_provider_id = std::move(inputs.provider_versions);
			snapshot.chats.push_back(std::move(inputs.chat));
			return snapshot;
		}

		bool HasTurnCheckpointTask(const AppState& app, std::string_view chat_id)
		{
			return std::ranges::any_of(app.turn_checkpoint_tasks, [chat_id](const AsyncTurnCheckpointTask& task) { return task.chat_id == chat_id; });
		}

		std::string GoalOwnerChatId(const ChatSession& chat)
		{
			return uam::strings::NonEmptyOrFallback(chat.goal_owner_chat_id, chat.id);
		}

		/// <summary>The reviewer workspace's version control system and a capped changed-file list, so the reviewer
		/// starts from the worker's actual edits with read commands that work there.</summary>
		struct ReviewWorkspace
		{
			std::optional<VcsType> vcs;
			std::string changes;
		};

		ReviewWorkspace ReviewWorkspaceChanges(const AppState& app, const ChatSession& chat)
		{
			// ponytail: synchronous local VCS read once per review; SSH reviewers detect and run git or svn themselves.
			// Move it to a background worker if large repositories stall the goal loop.
			if (!uam::paths::IsControllerLocalWorkspace(chat)) return {};
			// Git is preferred where both are present; Status falls back to whichever enabled system the workspace has.
			const VcsCommitStatus status = VcsCommitService().Status(app, chat, VcsType::Git, false); // paths only; the reviewer runs the diff itself
			if (!status.available) return {};
			ReviewWorkspace review{status.active_vcs_type, {}};
			if (!status.error.empty()) return review;
			std::vector<std::tuple<std::string, std::string, int, int>> files;
			for (const VcsChangedFile& file : status.changed_files) files.emplace_back(file.path, file.status, file.additions, file.deletions);
			review.changes = GoalService::SummarizeWorkspaceChanges(files);
			return review;
		}

		ChatSession* GoalOwnerChat(AppState& app, const ChatSession& chat)
		{
			return ChatDomainService().FindChatById(app, GoalOwnerChatId(chat));
		}

		bool ContinueGoalIterationInChat(AppState& app, ChatSession& chat,
		                                 AcpSessionState& session,
		                                 const std::string& prompt,
		                                 std::string_view turn_kind,
		                                 int repair_attempts,
		                                 const std::string& model_id,
		                                 bool fresh_session,
		                                 std::string* error_out = nullptr)
		{
			chat.goal_iteration_turn_kind = std::string(turn_kind);
			chat.goal_iteration_repair_attempts = std::max(0, repair_attempts);
			if (!ChatRepository::SaveChat(app.data_root, chat))
			{
				if (error_out != nullptr) *error_out = "The goal iteration state could not be persisted.";
				return false;
			}
			if (QueueGoalInternalPrompt(app, session, chat, prompt,
			                            turn_kind == kGoalTurnKindReview,
			                            model_id, fresh_session)) return true;
			if (error_out != nullptr)
			{
				*error_out = uam::strings::NonEmptyOrFallback(
				    session.last_error, "The goal iteration prompt could not be queued.");
			}
			return false;
		}

		void StopCompletedGoalIterationRuntime(AppState& app, const ChatSession& chat,
		                                       const AcpSessionState& session)
		{
			if ((!chat.goal_owner_chat_id.empty() || session.goal_internal_session) &&
			    session.queued_user_prompts.empty())
			{
				(void)StopAcpSession(app, chat.id);
			}
		}

		/// <summary>Goal diagnostics for one review decision: its answer, backend, latency and usage, never its reason text.</summary>
		void AppendGoalReviewDecisionDiagnostic(AcpSessionState& session, const std::string& goal_id, const DecisionResult& decision)
		{
			AppendAcpDiagnostic(session, "goal_loop", "goal_review_decision", "", "", false, 0, "",
			                    GoalLoopDiagnosticDetail(session, goal_id, "") + "\n" + DecisionService::DiagnosticDetail(decision));
		}

		/// <summary>Blocks a goal that has used its iteration allowance; every automatic continuation checks this first.</summary>
		bool BlockGoalAtIterationCap(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& owner_chat_id,
		                             const std::string& goal_id, Goal& goal, CefRefPtr<CefBrowser> browser)
		{
			// Stalled-loop auto-resumes run worker turns too, so unreviewed ones count until a review applies.
			if (goal.loop_count + goal.unreviewed_resume_count < GoalService::IterationLimit(ChatDomainService().FindChatById(app, owner_chat_id), goal, app.settings))
			{
				return false;
			}
			constexpr const char* blocker = "Maximum goal loop iterations reached";
			goal.last_diagnostic = "goal_blocked_max_loop_iterations_reached";
			GoalService::RecordBlocker(app, owner_chat_id, goal_id, blocker, kDecisionSourceFilter);
			(void)GoalService::UpdateGoalStatus(app, owner_chat_id, goal_id, GoalStatus::Blocked);
			AppendGoalLoopDiagnosticCause(session, "goal_blocked_max_loop_iterations_reached", goal_id, blocker);
			if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
			StopCompletedGoalIterationRuntime(app, chat, session);
			if (browser)
			{
				uam::PushStateUpdateIfChanged(browser, app);
			}
			return true;
		}

		void ContinueCompletedTurn(AppState& app,
		                           AcpSessionState& session,
		                           ChatSession& chat,
		                           CefRefPtr<CefBrowser> browser,
		                           bool continue_goal_loop,
		                           const std::string& completed_goal_turn_kind,
		                           bool completed_review_turn,
		                           const std::string& goal_id);
	}

	bool ScheduleTurnCheckpointPreflight(AppState& app, AcpSessionState& session, const ChatSession& chat)
	{
		session.turn_checkpoint_eligible = false;
		session.turn_start_head_sha.clear();
		session.turn_checkpoint_preflight_pending = false;
		session.turn_checkpoint_preflight_due = false;
		if (!app.settings.git_enabled || !uam::paths::IsGitWorktreeIsolated(chat))
		{
			return false;
		}
		if (HasTurnCheckpointTask(app, chat.id))
		{
			// The earlier check or checkpoint still reads this worktree; the waiting message is checked after it.
			session.turn_checkpoint_preflight_due = true;
			return false;
		}

		AsyncTurnCheckpointTask task;
		task.kind = AsyncTurnCheckpointTaskKind::Preflight;
		task.chat_id = chat.id;
		task.turn_serial = session.turn_serial;
		task.state = std::make_shared<AsyncTurnCheckpointState>();
		const std::shared_ptr<AsyncTurnCheckpointState> state = task.state;
		TurnCheckpointSnapshotInputs snapshot_inputs = CaptureTurnCheckpointSnapshot(app, chat);
		try
		{
			task.worker = std::make_unique<std::jthread>([state, snapshot_inputs = std::move(snapshot_inputs)](std::stop_token stop_token) mutable {
				try
				{
					AppState snapshot = BuildTurnCheckpointSnapshot(std::move(snapshot_inputs));
					std::string reason;
					state->eligible = GitWorktreeService().CanCheckpointTurn(snapshot, snapshot.chats.front(), &reason, stop_token);
					state->message = std::move(reason);
					state->head_sha = GitWorktreeService().WorktreeHead(snapshot, snapshot.chats.front(), stop_token);
				}
				catch (const std::exception& exception)
				{
					uam::diagnostics::Write(std::string("[checkpoint] Automatic checkpoint preflight failed: ") + exception.what());
					state->message = "The automatic checkpoint check failed.";
				}
				catch (...)
				{
					state->message = "Automatic checkpoint preflight failed unexpectedly.";
				}
				state->finished.store(true, std::memory_order_release);
			});
		}
		catch (const std::exception& exception)
		{
			uam::diagnostics::Write(std::string("[checkpoint] Could not start automatic checkpoint preflight: ") + exception.what());
			app.status_line = "Could not start the automatic checkpoint check.";
			return false;
		}
		session.turn_checkpoint_preflight_pending = true;
		app.worktree_operation_chat_ids.insert(chat.id);
		app.turn_checkpoint_tasks.push_back(std::move(task));
		return true;
	}

	bool OwnTurnCheckpointPreflightRunning(const AppState& app, const AcpSessionState& session)
	{
		return session.processing && session.turn_checkpoint_preflight_pending &&
		    std::ranges::any_of(app.turn_checkpoint_tasks, [&session](const AsyncTurnCheckpointTask& task)
		    { return task.kind == AsyncTurnCheckpointTaskKind::Preflight && task.chat_id == session.chat_id && task.turn_serial == session.turn_serial; });
	}

	namespace
	{
		bool ScheduleTurnCheckpointCommit(AppState& app,
		                                  AcpSessionState& session,
		                                  ChatSession& chat,
		                                  int assistant_message_index,
		                                  bool create_checkpoint,
		                                  const std::string& turn_start_head_sha,
		                                  const std::string& completed_goal_turn_kind,
		                                  bool completed_review_turn,
		                                  const std::string& goal_id)
		{
			if (!app.settings.git_enabled || assistant_message_index < 0 || assistant_message_index >= static_cast<int>(chat.messages.size()) ||
		    HasTurnCheckpointTask(app, chat.id))
			{
				return false;
			}

			AsyncTurnCheckpointTask task;
			task.kind = AsyncTurnCheckpointTaskKind::Commit;
			task.chat_id = chat.id;
			task.turn_serial = session.turn_serial;
			task.assistant_message_index = assistant_message_index;
			task.expected_message_created_at = chat.messages[assistant_message_index].created_at;
			task.completed_goal_turn_kind = completed_goal_turn_kind;
			task.completed_review_turn = completed_review_turn;
			task.goal_id = goal_id;
			task.state = std::make_shared<AsyncTurnCheckpointState>();
			const std::shared_ptr<AsyncTurnCheckpointState> state = task.state;
			TurnCheckpointSnapshotInputs snapshot_inputs = CaptureTurnCheckpointSnapshot(app, chat);
			try
			{
				task.worker = std::make_unique<std::jthread>([state, snapshot_inputs = std::move(snapshot_inputs), assistant_message_index, create_checkpoint, turn_start_head_sha](std::stop_token stop_token) mutable {
					try
					{
						AppState snapshot = BuildTurnCheckpointSnapshot(std::move(snapshot_inputs));
						GitTurnCheckpointResult result;
						// Without a clean start the turn gets no rollback point, but a branch still needs to know where it ended.
						if (create_checkpoint) result = GitWorktreeService().CreateTurnCheckpoint(snapshot, snapshot.chats.front(), assistant_message_index, stop_token, false, turn_start_head_sha);
						else result.ok = true;
						state->head_sha = GitWorktreeService().WorktreeHead(snapshot, snapshot.chats.front(), stop_token);
						state->ok = result.ok;
						state->changed = result.changed;
						state->checkpoint_sha = result.checkpoint_sha;
						state->parent_sha = result.parent_sha;
						state->message = result.message;
					}
					catch (const std::exception& exception)
					{
						uam::diagnostics::Write(std::string("[checkpoint] Automatic checkpoint failed: ") + exception.what());
						state->message = "Automatic turn checkpoint failed.";
					}
					catch (...)
					{
						state->message = "Automatic checkpoint failed unexpectedly.";
					}
					state->finished.store(true, std::memory_order_release);
				});
			}
			catch (const std::exception& exception)
			{
				uam::diagnostics::Write(std::string("[checkpoint] Could not start automatic checkpoint: ") + exception.what());
				app.status_line = "Could not start the automatic checkpoint.";
				return false;
			}
			app.pending_chat_save_at_by_chat_id.erase(chat.id);
			app.worktree_operation_chat_ids.insert(chat.id);
			session.turn_checkpoint_commit_pending = true;
			session.goal_resume_suppressed = true;
			app.turn_checkpoint_tasks.push_back(std::move(task));
			return true;
		}
	}

bool GoalBackgroundWorkIsLive(const AcpSessionState& session)
{
	return session.claude_self_started_turn || ProviderRuntimeRegistry::ResolveById(session.provider_id).AcpBackgroundTaskCount(session) > 0;
}

// A provider reports a finished background task before it starts its own turn about it; starting a new process in between would end that turn.
constexpr double kGoalBackgroundSettleSeconds = 2.0;

static bool GoalBackgroundWorkJustEnded(const AcpSessionState& session, double now_seconds)
{
	return session.running && session.goal_background_work_seen_at && now_seconds - *session.goal_background_work_seen_at < kGoalBackgroundSettleSeconds;
}

bool GoalContinuationMustWait(const AcpSessionState& session, const Goal& goal)
{
	return AcpSessionHasActiveTurn(session) || (!GoalService::IsProviderManaged(goal) &&
	    (GoalBackgroundWorkIsLive(session) || GoalBackgroundWorkJustEnded(session, GetAppTimeSeconds())));
}

/// Starts the next worker turn after a review. The review process may still be ending because the reviewer left work of its own
/// running; the poll then continues the goal once it is gone.
static void QueueWorkerAfterReview(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& prompt, const std::string& model_id, const std::string& goal_id)
{
	if (QueueGoalInternalPrompt(app, session, chat, prompt, false, model_id, true) || !session.local_stop_pending || !chat.goal_owner_chat_id.empty()) return;
	chat.goal_pending_continuation_id = goal_id;
	SaveChatQuietly(app, chat);
}

/// Counts a finished worker turn's tokens for its goal, less what was counted when its review started waiting. Returns the turn's total.
static std::int64_t ChargeGoalWorkerTurn(AppState& app, AcpSessionState& session, const ChatSession& chat, const std::string& goal_id, std::int64_t already_charged)
{
	if (ProviderRuntimeRegistry::ResolveById(session.provider_id).AcpAccountsGoalUsage()) return 0;
	// Count the provider-reported usage of the worker turn, as reviews do; the text estimate is only a labelled fallback.
	const auto& receipt = session.goal_review_usage;
	const bool reported = !receipt.consumed && receipt.turn_serial == session.turn_serial && receipt.tokens &&
	    !receipt.session_id.empty() && receipt.session_id == session.session_id;
	const std::int64_t worker_tokens = reported ? *receipt.tokens : EstimateGoalTurnTokens(chat, session);
	if (!reported) AppendGoalLoopDiagnostic(session, "goal_worker_usage_estimated", goal_id);
	GoalService::RecordTurnCompletion(app, GoalOwnerChatId(chat), goal_id, std::max<std::int64_t>(0, worker_tokens - already_charged));
	return std::max(worker_tokens, already_charged);
}

bool ResumeGoal(AppState& app, const std::string& chat_id, const std::string& goal_id, std::string* error_out, bool restart, bool user_action, bool replace_native, GoalResumeStage stage, std::function<bool()> admitted_owner, std::function<bool()> continuation_owned,
    std::function<void(bool, std::string)> completion)
{
	if (stage == GoalResumeStage::AfterReceipt && (!admitted_owner || !admitted_owner()))
	{
		if (error_out != nullptr) *error_out = "The goal changed before it could be saved.";
		return false;
	}
	ChatSession* chat = ChatDomainService().FindChatById(app, chat_id);
	Goal* goal = GoalService::FindGoalById(app, chat_id, goal_id);
	AcpSessionState* session = FindAcpSessionForChat(app, chat_id);
	if (chat == nullptr || goal == nullptr)
	{
		if (error_out != nullptr) *error_out = "Goal not found.";
		return false;
	}
	if (chat->imported_read_only)
	{
		if (error_out != nullptr) *error_out = "Imported transcripts are read-only; create a new chat in a workspace to continue.";
		return false;
	}
	if (goal->status == GoalStatus::Complete && !restart)
	{
		if (error_out != nullptr) *error_out = "Completed goals cannot be resumed.";
		return false;
	}
	if (!chat->active_goal_id.empty() && chat->active_goal_id != goal_id)
	{
		if (error_out != nullptr) *error_out = "Another goal is already active in this chat.";
		return false;
	}
	std::string resume_error;
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById(chat->provider_id);
	if (!runtime.OnAcpValidateGoalResume(*chat, *goal, app.settings, restart, resume_error))
	{
		if (error_out != nullptr)
		{
			*error_out = uam::strings::NonEmptyOrFallback(resume_error, "This provider cannot resume this goal.");
		}
		return false;
	}
	// A metered turn's captured revision owns its usage until retirement. Resetting
	// the budget during that turn would discard charges from the old revision.
	const bool current_turn = session && (session->processing || AcpSessionIsWaitingForInput(*session) || session->prompt_request_id != 0 || AcpSessionHasPendingCancel(*session) || !session->queued_prompt.empty());
	if (restart && runtime.AcpAccountsGoalUsage() && (current_turn || AcpStopInProgress(app, chat_id)))
	{
		if (error_out)
			*error_out = "Pause the current turn and wait for it to stop before restarting the goal budget.";
		return false;
	}
	if (!GoalService::IsProviderManaged(*goal) && (session == nullptr || !GoalContinuationMustWait(*session, *goal)))
	{
		const WorktreeLaunchPreparationResult workspace = PrepareWorktreeForLaunch(app, *chat);
		if (workspace.state != WorktreeLaunchPreparationState::Ready)
		{
			if (error_out) *error_out = workspace.state == WorktreeLaunchPreparationState::Pending
			    ? "Workspace preparation is still running; resume after it finishes." : workspace.error;
			return false;
		}
	}
	if (session == nullptr && !GoalService::IsProviderManaged(*goal))
	{
		session = &EnsureAcpSessionForChat(app, *chat);
	}
	if (session == nullptr || (GoalService::IsProviderManaged(*goal) && !AcpSessionHasActiveTurn(*session) && !CanQueueGoalInternalPrompt(*session)))
	{
		if (error_out != nullptr) *error_out = "The provider is not ready to resume this goal.";
		return false;
	}
	if (stage == GoalResumeStage::Normal && !restart && !GoalService::IsProviderManaged(*goal) && goal->status == GoalStatus::Active && chat->active_goal_id == goal_id && session != nullptr && GoalContinuationMustWait(*session, *goal)) return true;
	if (!restart && session->codex_goal_native_active && goal->status == GoalStatus::Active && chat->active_goal_id == goal_id &&
		CodexGoalReceiptMatchesOwner(*session, *chat, session->codex_goal_owner, session->session_id)) return true;
	std::string prompt = GoalService::IsProviderManaged(*goal)
	                         ? uam::strings::Trim(goal->provider_command + " " + goal->objective)
	                         : uam::strings::Trim(goal->last_next_prompt);
	if (prompt.empty())
	{
		prompt = GoalService::BuildContinuationPrompt(*goal, goal->tokens_used, goal->token_budget);
	}
	ChatSession previous_chat;
	if (stage == GoalResumeStage::Normal) previous_chat = *chat;
	if (stage != GoalResumeStage::AfterReceipt)
	{
		if (restart)
		{
			goal->status = GoalStatus::Paused;
			goal->tokens_used = 0;
			goal->loop_count = 0;
			goal->unreviewed_resume_count = 0;
			goal->limit_resets_at_epoch_s = 0;
			goal->blocked_turn_count = 0;
			goal->last_blocker.clear();
			goal->last_blocker_kind.clear();
			goal->last_diagnostic.clear();
			GoalService::ClearDecision(*goal);
			goal->last_verification.clear();
			goal->completed_items.clear();
			goal->remaining_items.clear();
			goal->current_step.clear();
			goal->last_next_prompt.clear();
			goal->same_next_prompt_count = 0;
			goal->last_assistant_text.clear();
			goal->same_assistant_text_count = 0;
			prompt = GoalService::IsProviderManaged(*goal) ? uam::strings::Trim(goal->provider_command + " " + goal->objective) : GoalService::BuildContinuationPrompt(*goal, 0, goal->token_budget);
		}
		if (!GoalService::IsProviderManaged(*goal))
		{
			const ProviderChatDefaults defaults =
			    uam::provider_chat_defaults::ForProvider(app.settings, chat->provider_id, chat->execution_host_id);
			goal->worker_model_id = uam::strings::NonEmptyOrFallback(
			    chat->model_id,
			    uam::strings::NonEmptyOrFallback(defaults.model_id, goal->worker_model_id));
			goal->reviewer_model_id = uam::strings::NonEmptyOrFallback(
			    chat->reviewer_model_id,
			    uam::strings::NonEmptyOrFallback(defaults.reviewer_model_id,
			                                     uam::strings::NonEmptyOrFallback(goal->reviewer_model_id,
			                                                                      GoalService::DefaultReviewerModelId(*chat, goal->worker_model_id))));
		}
		if (!GoalService::SetActiveGoal(app, chat_id, goal_id, nullptr, nullptr, stage == GoalResumeStage::PrepareOnly))
		{
			if (stage == GoalResumeStage::Normal) *chat = previous_chat;
			if (error_out != nullptr) *error_out = "Failed to activate the goal.";
			return false;
		}
		const bool active_turn = GoalContinuationMustWait(*session, *goal);
		chat->goal_pending_continuation_id = active_turn && !(chat->provider_id == uam::provider_ids::kCodexCli && GoalService::IsProviderManaged(*goal)) ? goal_id : "";
		if (stage == GoalResumeStage::PrepareOnly)
		{
			// The poll loop must not execute this continuation before the CEF receipt.
			chat->goal_pending_continuation_id.clear();
			return true;
		}
		if (!ChatRepository::SaveChat(app.data_root, *chat))
		{
			*chat = previous_chat;
			if (error_out != nullptr) *error_out = "Failed to persist the active goal.";
			return false;
		}
	}
	const std::string model_id = GoalService::IsProviderManaged(*goal) ? chat->model_id : GoalService::WorkerModelId(*chat, *goal);
	const bool active_turn = GoalContinuationMustWait(*session, *goal);
	if (chat->provider_id == uam::provider_ids::kCodexCli && GoalService::IsProviderManaged(*goal))
	{
		chat->goal_pending_continuation_id.clear();
		return StartCodexNativeGoal(app, *session, *chat, *goal, user_action, error_out, replace_native || restart);
	}
	if (active_turn)
	{
		if (stage == GoalResumeStage::AfterReceipt)
		{
			chat->goal_pending_continuation_id = goal_id;
			ScheduleChatSave(app, *chat, 0.0);
		}
		return true;
	}
	const bool deferred_queue = stage == GoalResumeStage::AfterReceipt && continuation_owned && completion;
	if (!QueueGoalInternalPrompt(app, *session, *chat, prompt, false, model_id,
	                             !GoalService::IsProviderManaged(*goal),
	                             stage == GoalResumeStage::AfterReceipt ? std::move(continuation_owned) : std::function<bool()>{},
	                             stage == GoalResumeStage::AfterReceipt ? std::move(completion) : std::function<void(bool, std::string)>{}))
	{
		if (stage == GoalResumeStage::AfterReceipt)
		{
			ScheduleChatSave(app, *chat, 0.0);
			if (error_out != nullptr) *error_out = uam::strings::NonEmptyOrFallback(session->last_error, "Failed to queue the goal continuation.");
			return false;
		}
		chat->goals = previous_chat.goals;
		chat->active_goal_id = previous_chat.active_goal_id;
		chat->goal_command_revision = previous_chat.goal_command_revision;
		chat->goal_pending_continuation_id = previous_chat.goal_pending_continuation_id;
		if (!ChatRepository::SaveChat(app.data_root, *chat)) ScheduleChatSave(app, *chat, 0.0);
		if (error_out != nullptr) *error_out = uam::strings::NonEmptyOrFallback(session->last_error, "Failed to queue the goal continuation.");
		return false;
	}

	if (deferred_queue) return true;
	session->crash_restart_attempts = 0;
	session->goal_resume_suppressed = false;
	return true;
}

bool HandleGoalReviewCompletion(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser)
{
	const bool iteration_review = !chat.goal_owner_chat_id.empty() &&
	                              chat.goal_iteration_turn_kind == kGoalTurnKindReview;
	if (!session.goal_review_turn && !iteration_review)
	{
		return false;
	}

	const std::string owner_chat_id = GoalOwnerChatId(chat);
	const std::string goal_id = iteration_review ? chat.goal_iteration_goal_id : session.goal_review_goal_id;
	if (session.goal_review_usage.consumed) return true;
	const std::optional<std::int64_t> review_tokens = session.goal_review_usage.turn_serial == session.turn_serial &&
	    !session.goal_review_usage.session_id.empty() && session.goal_review_usage.session_id == session.session_id
	    ? session.goal_review_usage.tokens : std::nullopt;
	session.goal_review_usage.turn_serial = session.turn_serial;
	session.goal_review_usage.consumed = true;
	const std::string review_user_prompt = session.goal_review_user_prompt;
	const std::string review_assistant_text = session.goal_review_assistant_text;
	const std::string review_text = MessageTextForGoalReview(chat, session.turn_assistant_message_index);
	const int review_repair_attempts = iteration_review
	                                     ? chat.goal_iteration_repair_attempts
	                                     : session.goal_review_repair_attempts;
	const AcpSessionState::GoalReviewDecisionTiming review_timing = session.goal_review_decision;
	const std::int64_t review_finished_ms = DecisionService::NowMs();
	ClearGoalReviewState(session);
	Goal* active_review_goal = GoalService::FindActiveGoal(app, owner_chat_id);
	if (active_review_goal != nullptr && active_review_goal->id == goal_id)
	{
		if (review_tokens)
		{
			GoalService::RecordTurnCompletion(app, owner_chat_id, goal_id, *review_tokens);
			if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
			// Account the completed review before admitting a repair or consuming a decision.
			if (GoalService::FindActiveGoal(app, owner_chat_id) == nullptr)
			{
				StopCompletedGoalIterationRuntime(app, chat, session);
				if (browser) uam::PushStateUpdateIfChanged(browser, app);
				return true;
			}
		}
		else
		{
			AppendGoalLoopDiagnostic(session, "goal_review_usage_unknown", goal_id);
		}
	}

	// The review is a Choice answered by the chat-provider backend; only a reply it validates is a model decision.
	const DecisionRequest review_request = GoalService::ReviewDecisionRequest();
	std::string review_model_id = session.goal_turn_model_id;
	if (const Goal* reviewed_goal = GoalService::FindGoalById(app, owner_chat_id, goal_id); reviewed_goal != nullptr)
	{
		const ChatSession* reviewer_chat = GoalOwnerChat(app, chat);
		// The turn's own model outranks the chat's current selection, which can change during the turn.
		review_model_id = uam::strings::NonEmptyOrFallback(session.goal_turn_model_id, uam::strings::NonEmptyOrFallback(
		    GoalService::ReviewerModelId(reviewer_chat != nullptr ? *reviewer_chat : chat, *reviewed_goal, &session), session.current_model_id));
	}
	// A repaired decision costs both turns; one unknown turn leaves the total unknown.
	std::optional<std::int64_t> decision_tokens = review_tokens;
	if (review_timing.repaired) decision_tokens = review_timing.earlier_tokens && review_tokens ? std::optional<std::int64_t>(*review_timing.earlier_tokens + *review_tokens) : std::nullopt;
	const DecisionRun review_run{review_model_id, review_timing.started_ms, review_finished_ms, decision_tokens};
	// The review ran as a chat-provider turn, so that backend reads the answer; the goal's own rules (a next prompt
	// and progress for continue, evidence for complete) can only reject it.
	std::optional<GoalService::ReviewDecision> parsed;
	const Goal* parse_goal = GoalService::FindGoalById(app, owner_chat_id, goal_id);
	const std::optional<DecisionResult> verdict = DecisionService::FromReply(DecisionService::ChatProviderBackend(), review_request, review_text, review_run,
	    [&parsed, &review_request, parse_goal](std::string_view reply, const DecisionAnswer& answer) {
		    parsed = GoalService::ParseReviewDecision(std::string(reply), parse_goal);
		    if (!parsed.has_value()) return false;
		    std::string choice = uam::strings::ToLowerAscii(uam::strings::Trim(answer.choice));
		    for (const auto& [spelling, option] : review_request.option_aliases)
			    if (choice == uam::strings::ToLowerAscii(uam::strings::Trim(spelling))) choice = option;
		    return parsed->decision == choice;
	    });
	if (!verdict.has_value())
	{
		Goal* active_goal = GoalService::FindActiveGoal(app, owner_chat_id);
		// A review picked up again after a restart has no saved conversation to repair in, and most providers cannot be sent a prompt without one.
		const bool can_repair = !session.goal_internal_session || !session.session_id.empty() || ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpCanSendPromptWithoutSessionId();
		if (can_repair && review_repair_attempts == 0 && active_goal != nullptr && active_goal->id == goal_id)
		{
			if (!iteration_review)
			{
				session.goal_review_scheduled = true;
				session.goal_review_goal_id = goal_id;
				session.goal_review_user_prompt = review_user_prompt;
				session.goal_review_assistant_text = review_assistant_text;
				session.goal_review_repair_attempts = 1;
			}
			const std::string repair_prompt =
			    "Your previous goal review was not usable: it needs one decision in the format below. This is the only repair attempt. "
			    "Do not call tools. Output exactly one valid JSON object and nothing else. "
			    "For continue use {\"decision\":\"continue\",\"reason\":\"...\",\"nextPrompt\":\"...\",\"progressUpdate\":{\"completed\":[],\"remaining\":[\"next step\"],\"currentStep\":\"next step\",\"lastVerification\":\"...\"}}. "
			    "For blocked use {\"decision\":\"blocked\",\"reason\":\"...\",\"blockerKind\":\"transient\"}; " + std::string(GoalService::kReviewBlockerKindsText) + " "
			    "For complete use {\"decision\":\"complete\",\"reason\":\"...\",\"evidence\":[\"one concrete item\"],\"progressUpdate\":{\"completed\":[\"every step\"],\"remaining\":[],\"currentStep\":\"\",\"lastVerification\":\"...\"}}; "
			    "complete is only valid when nothing remains, otherwise use continue.";
			// Model replies stay out of the diagnostic log; the reply itself remains in the private review transcript.
			AppendGoalLoopDiagnostic(session, "review_json_invalid_retry", goal_id);
			const ChatSession* model_chat = GoalOwnerChat(app, chat);
			if (model_chat == nullptr) model_chat = &chat;
			if (iteration_review
				        ? ContinueGoalIterationInChat(app, chat, session, repair_prompt,
				                                      kGoalTurnKindReview, 1,
				                                      GoalService::ReviewerModelId(*model_chat, *active_goal, &session), false)
				        : QueueGoalInternalPrompt(app, session, chat, repair_prompt, true,
				                                  GoalService::ReviewerModelId(chat, *active_goal, &session)))
			{
				// The repair belongs to the same decision: its latency runs from the first request and its cost includes this turn.
				session.goal_review_decision.started_ms = review_timing.started_ms;
				session.goal_review_decision.repaired = true;
				// After a restart a decision can be repaired again; it keeps the cost of every earlier turn.
				session.goal_review_decision.earlier_tokens = decision_tokens;
				return true;
			}
			ClearGoalReviewState(session);
		}

		const DecisionResult fallback = DecisionService::Fallback(review_request, "blocked", can_repair || review_repair_attempts > 0 ? "Goal reviewer did not return a usable review after one repair attempt." : "Goal reviewer did not return a usable review, and its reconnected session cannot be asked again.", review_run);
		if (Goal* goal = GoalService::FindGoalById(app, owner_chat_id, goal_id); goal != nullptr)
		{
			goal->last_diagnostic = "goal_blocked_invalid_review";
			GoalService::RecordBlocker(app, owner_chat_id, goal_id, fallback.reason, fallback.attribution);
			(void)GoalService::UpdateGoalStatus(app, owner_chat_id, goal_id, GoalStatus::Blocked);
		}
		AppendGoalReviewDecisionDiagnostic(session, goal_id, fallback);
		AppendGoalLoopDiagnostic(session, "goal_blocked_invalid_review", goal_id);
		if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
		StopCompletedGoalIterationRuntime(app, chat, session);
		if (browser)
		{
			uam::PushStateUpdateIfChanged(browser, app);
		}
		return true;
	}

	// The check parsed this reply; a verdict is only returned when the check accepted it.
	GoalService::ReviewDecision decision = std::move(*parsed);
	// Only a reply the decision interface validated reaches here, so this is the sole model attribution.
	decision.attribution = verdict->attribution;
	AppendGoalReviewDecisionDiagnostic(session, goal_id, *verdict);
	if (decision.decision == "complete")
	{
		if (Goal* goal = GoalService::FindGoalById(app, owner_chat_id, goal_id); goal != nullptr)
		{
			ApplyGoalProgressUpdate(*goal, decision);
		}
		(void)GoalService::UpdateGoalStatus(app, owner_chat_id, goal_id, GoalStatus::Complete);
		if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
		StopCompletedGoalIterationRuntime(app, chat, session);
		if (browser)
		{
			uam::PushStateUpdateIfChanged(browser, app);
		}
		return true;
	}
	const auto stop_at_loop_cap = [&](Goal& active_goal) { return BlockGoalAtIterationCap(app, session, chat, owner_chat_id, goal_id, active_goal, browser); };
	if (decision.decision == "blocked")
	{
		if (Goal* goal = GoalService::FindGoalById(app, owner_chat_id, goal_id); goal != nullptr)
		{
			ApplyGoalProgressUpdate(*goal, decision);
			goal->last_blocker_kind = decision.blocker_kind;
		}
		GoalService::RecordBlocker(app, owner_chat_id, goal_id, decision.reason, decision.attribution);
		if (GoalBlockerStopsImmediately(decision.blocker_kind))
		{
			(void)GoalService::UpdateGoalStatus(app, owner_chat_id, goal_id, GoalStatus::Blocked);
		}
		if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
		if (Goal* active_goal = GoalService::FindActiveGoal(app, owner_chat_id); active_goal != nullptr && active_goal->id == goal_id && !GoalBlockerStopsImmediately(decision.blocker_kind) && session.queued_user_prompts.empty())
		{
			if (stop_at_loop_cap(*active_goal)) return true;
			const ChatSession* model_chat = GoalOwnerChat(app, chat);
			if (model_chat == nullptr) model_chat = &chat;
			const std::string worker_prompt = GoalService::BuildContinuationPrompt(*active_goal, active_goal->tokens_used, active_goal->token_budget, model_chat->small_model_mode, active_goal->current_step);
			QueueWorkerAfterReview(app, session, chat, worker_prompt, GoalService::WorkerModelId(*model_chat, *active_goal), goal_id);
		}
		else
		{
			StopCompletedGoalIterationRuntime(app, chat, session);
		}
		if (browser)
		{
			uam::PushStateUpdateIfChanged(browser, app);
		}
		return true;
	}

	Goal* active_goal = GoalService::FindActiveGoal(app, owner_chat_id);
	if (active_goal == nullptr || active_goal->id != goal_id)
	{
		StopCompletedGoalIterationRuntime(app, chat, session);
		return true;
	}

	ApplyGoalProgressUpdate(*active_goal, decision);
	active_goal->blocked_turn_count = 0;
	active_goal->last_blocker.clear();
	active_goal->last_blocker_kind.clear();
	if (stop_at_loop_cap(*active_goal))
	{
		return true;
	}
	const std::string follow_up = NormalizeGoalNextPrompt(decision.next_prompt);
	if (active_goal->last_next_prompt == follow_up)
	{
		active_goal->same_next_prompt_count += 1;
	}
	else
	{
		active_goal->last_next_prompt = follow_up;
		active_goal->same_next_prompt_count = 1;
	}
	if (active_goal->same_next_prompt_count >= 3)
	{
		GoalService::RecordBlocker(app, owner_chat_id, goal_id, "Goal reviewer repeated the same next prompt.", kDecisionSourceFilter);
		(void)GoalService::UpdateGoalStatus(app, owner_chat_id, goal_id, GoalStatus::Blocked);
		AppendGoalLoopDiagnostic(session, "goal_blocked_repeated_next_prompt", goal_id, follow_up);
		if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
		StopCompletedGoalIterationRuntime(app, chat, session);
		if (browser)
		{
			uam::PushStateUpdateIfChanged(browser, app);
		}
		return true;
	}
	if (!session.queued_user_prompts.empty())
	{
		(void)GoalService::UpdateGoalStatus(app, owner_chat_id, goal_id, GoalStatus::Paused);
		chat.goal_iteration_turn_kind.clear();
		if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
		SaveChatQuietly(app, chat);
		return true;
	}
	if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
	const ChatSession* model_chat = GoalOwnerChat(app, chat);
	if (model_chat == nullptr) model_chat = &chat;
	const std::string worker_prompt = model_chat->small_model_mode
	                                  ? GoalService::BuildContinuationPrompt(*active_goal, active_goal->tokens_used, active_goal->token_budget, true, follow_up)
	                                  : follow_up;
	QueueWorkerAfterReview(app, session, chat, worker_prompt, GoalService::WorkerModelId(*model_chat, *active_goal), goal_id);
	if (browser)
	{
		uam::PushStateUpdateIfChanged(browser, app);
	}
	return true;
}

void ScheduleGoalReviewAfterSuccessfulTurn(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser)
{
	const bool goal_iteration = !chat.goal_owner_chat_id.empty();
	if (session.goal_review_turn || session.goal_review_scheduled)
	{
		AppendGoalLoopDiagnostic(session, "skip_schedule_already_in_progress", session.goal_review_goal_id);
		return;
	}
	if (session.goal_turn_kind == kGoalTurnKindReview ||
	    (goal_iteration && chat.goal_iteration_turn_kind == kGoalTurnKindReview))
	{
		AppendGoalLoopDiagnostic(session, "skip_schedule_after_review_turn", session.goal_review_goal_id);
		return;
	}
	if (session.turn_assistant_message_index < 0 ||
	    (session.turn_user_message_index < 0 && session.goal_turn_kind != kGoalTurnKindWorkerContinuation))
	{
		AppendGoalLoopDiagnostic(session, "skip_schedule_missing_turn_indexes", session.goal_review_goal_id);
		return;
	}

	const std::string recent_user_prompt = session.turn_user_message_index >= 0
	                                       ? MessageTextForGoalReview(chat, session.turn_user_message_index)
	                                       : session.goal_review_user_prompt;
	const std::string recent_assistant_text = MessageTextForGoalReview(chat, session.turn_assistant_message_index);
	if (uam::strings::Trim(recent_user_prompt).empty() || uam::strings::Trim(recent_assistant_text).empty())
	{
		AppendGoalLoopDiagnostic(session, "skip_schedule_empty_turn_text", session.goal_review_goal_id, recent_assistant_text);
		return;
	}
	// Review turns returned above; a worker reply shaped like a decision is still worker output and gets reviewed.

	const std::string owner_chat_id = GoalOwnerChatId(chat);
	Goal* active_goal = GoalService::FindActiveGoal(app, owner_chat_id);
	if (active_goal == nullptr || active_goal->objective.empty())
	{
		AppendGoalLoopDiagnostic(session, "skip_schedule_no_active_goal", session.goal_review_goal_id);
		return;
	}
	if (GoalService::IsProviderManaged(*active_goal))
	{
		AppendGoalLoopDiagnostic(session, "skip_schedule_provider_managed", active_goal->id);
		return;
	}

	// Local models can degenerate into emitting the same output every turn.
	// Three identical back-to-back worker outputs make the reviewer loop-aware
	// so it changes approach or reports blocked, instead of continuing blindly.
	const std::string worker_text = uam::strings::Trim(recent_assistant_text);
	if (worker_text == active_goal->last_assistant_text)
	{
		active_goal->same_assistant_text_count += 1;
	}
	else
	{
		active_goal->last_assistant_text = worker_text;
		active_goal->same_assistant_text_count = 1;
	}
	if (active_goal->same_assistant_text_count >= 3)
	{
		AppendGoalLoopDiagnostic(session, "goal_loop_detected_review_notified", active_goal->id, worker_text);
	}

	(void)ChargeGoalWorkerTurn(app, session, chat, active_goal->id, session.goal_review_wait ? session.goal_review_wait->charged_tokens : 0);
	if (!ProviderRuntimeRegistry::ResolveById(session.provider_id).AcpAccountsGoalUsage()) session.goal_review_usage.turn_serial = -1; // Charged once; a late usage report for this turn is ignored.
	active_goal = GoalService::FindActiveGoal(app, owner_chat_id);
	if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
	if (active_goal == nullptr)
	{
		if (browser)
		{
			uam::PushStateUpdateIfChanged(browser, app);
		}
		return;
	}

	const std::string goal_id = active_goal->id;
	const ChatSession* model_chat = GoalOwnerChat(app, chat);
	if (model_chat == nullptr) model_chat = &chat;
	const ReviewWorkspace review_workspace = ReviewWorkspaceChanges(app, chat);
	const std::string review_prompt = GoalService::BuildReviewPrompt(
	    *active_goal, recent_user_prompt, recent_assistant_text,
	    active_goal->same_assistant_text_count, model_chat->small_model_mode, review_workspace.changes, review_workspace.vcs);
	AppendGoalLoopDiagnostic(session, "schedule_review", goal_id, recent_assistant_text);
	std::string queue_error;
	// A review runs in Plan. Without that mode every review would be refused, so stop before more unreviewed work.
	const bool reviewable = ResolveAcpModeTarget(session, uam::approval_modes::kPlanApprovalMode).error.empty();
	if (!reviewable) queue_error = "This agent has no Plan mode, so UAM cannot review the goal without risking changes.";
	const bool queued = !reviewable ? false : goal_iteration
	                      ? ContinueGoalIterationInChat(app, chat, session, review_prompt,
	                                                    kGoalTurnKindReview, 0,
	                                                    GoalService::ReviewerModelId(*model_chat, *active_goal, &session),
	                                                    true,
	                                                    &queue_error)
	                      : QueueGoalInternalPrompt(app, session, chat, review_prompt, true,
	                                                GoalService::ReviewerModelId(chat, *active_goal, &session), true);
	if (queued && !goal_iteration)
	{
		session.goal_review_scheduled = true;
		session.goal_review_goal_id = goal_id;
		session.goal_review_user_prompt = recent_user_prompt;
		session.goal_review_assistant_text = recent_assistant_text;
		session.goal_review_repair_attempts = 0;
	}
	if (!queued)
	{
		AppendGoalLoopDiagnosticCause(session, "queue_review_failed", goal_id, queue_error);
		ClearGoalReviewState(session);
		GoalService::RecordBlocker(app, owner_chat_id, goal_id,
		                           uam::strings::NonEmptyOrFallback(queue_error, "The private goal review could not start."), kDecisionSourceFallback);
		(void)GoalService::UpdateGoalStatus(app, owner_chat_id, goal_id, GoalStatus::Blocked);
		if (ChatSession* owner = ChatDomainService().FindChatById(app, owner_chat_id); owner != nullptr) SaveChatQuietly(app, *owner);
	}
}

void ClearGoalLimitWait(AppState& app, const ChatSession& chat)
{
	Goal* goal = GoalService::FindActiveGoal(app, GoalOwnerChatId(chat));
	if (goal == nullptr || goal->limit_resets_at_epoch_s == 0) return;
	goal->limit_resets_at_epoch_s = 0;
	goal->last_diagnostic.clear();
}

bool ResumeStalledGoalLoopIfNeeded(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser, double now_seconds)
{
	if (!chat.goal_owner_chat_id.empty())
	{
		return false;
	}
	if (chat.claude_quota_continuation.state == "waiting" || chat.claude_quota_continuation.state == "held" ||
	    session.goal_resume_suppressed || !CanQueueGoalInternalPrompt(session) || session.goal_review_wait || GoalBackgroundWorkIsLive(session))
	{
		return false;
	}

	Goal* active_goal = GoalService::FindActiveGoal(app, chat.id);
	if (active_goal == nullptr || active_goal->objective.empty())
	{
		return false;
	}
	if (GoalService::IsProviderManaged(*active_goal))
	{
		return false;
	}
	// Only resume a loop that has already run a turn; a freshly created goal
	// waits for the user's first prompt.
	if (active_goal->loop_count == 0 && active_goal->tokens_used == 0)
	{
		return false;
	}
	if (session.last_runtime_activity_time_s <= 0.0 || now_seconds - session.last_runtime_activity_time_s < kGoalLoopResumeIdleSeconds)
	{
		return false;
	}
	if (session.provider_id == uam::provider_ids::kClaudeCli && active_goal->limit_resets_at_epoch_s > uam::time::TimestampNowSec())
	{
		return false;
	}
	ClearGoalLimitWait(app, chat);
	if (BlockGoalAtIterationCap(app, session, chat, chat.id, active_goal->id, *active_goal, browser))
	{
		return true;
	}

	// Counted per goal and reset only by an applied review, so turn starts and completions cannot reopen the allowance.
	if (active_goal->unreviewed_resume_count >= kGoalMaxUnreviewedResumes)
	{
		const std::string goal_id = active_goal->id;
		active_goal->last_diagnostic = "goal_blocked_auto_resume_exhausted";
		GoalService::RecordBlocker(app, chat.id, goal_id, "Goal stopped: " + std::to_string(kGoalMaxUnreviewedResumes) + " automatic resumes in a row produced no goal review.", kDecisionSourceFallback);
		(void)GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Blocked);
		AppendGoalLoopDiagnostic(session, "goal_blocked_auto_resume_exhausted", goal_id);
		SaveChatQuietly(app, chat);
		if (browser)
		{
			uam::PushStateUpdateIfChanged(browser, app);
		}
		return true;
	}

	active_goal->unreviewed_resume_count += 1;
	SaveChatQuietly(app, chat);
	// The session is idle, so any remaining goal-turn flags are leftovers of a
	// failed queue or write; clear them before resuming.
	session.goal_turn_kind.clear();
	ClearGoalReviewState(session);
	AppendGoalLoopDiagnostic(session, "auto_resume_stalled_goal_loop", active_goal->id);
	const std::string goal_id = active_goal->id;
	const std::string prompt = GoalService::BuildContinuationPrompt(
	    *active_goal, active_goal->tokens_used, active_goal->token_budget,
	    chat.small_model_mode, active_goal->current_step);
	if (!QueueGoalInternalPrompt(app, session, chat, prompt, false,
	                             GoalService::WorkerModelId(chat, *active_goal), true))
	{
		AppendGoalLoopDiagnosticCause(session, "auto_resume_goal_iteration_failed", goal_id, session.last_error);
	}
	if (browser)
	{
		uam::PushStateUpdateIfChanged(browser, app);
	}
	return true;
}

namespace
{
	/// Keeps a finished worker turn's review for later while the turn's background work runs. A turn the provider starts by
	/// itself meanwhile replaces the reply under review and keeps the request it belongs to. False when nothing has to wait.
	bool HoldGoalReviewForBackgroundWork(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& completed_goal_turn_kind)
	{
		const Goal* active_goal = GoalService::FindActiveGoal(app, GoalOwnerChatId(chat));
		const bool waiting = session.goal_review_wait && !session.goal_review_wait->ready;
		if (active_goal == nullptr || session.turn_assistant_message_index < 0 || (!waiting && !GoalBackgroundWorkIsLive(session))) return false;
		const std::string goal_id = active_goal->id;
		if (!session.goal_review_wait)
		{
			session.goal_review_wait = AcpSessionState::GoalReviewWait{goal_id, completed_goal_turn_kind, session.goal_review_user_prompt, session.turn_user_message_index};
			AppendGoalLoopDiagnostic(session, "review_waits_for_background_work", goal_id);
		}
		session.goal_review_wait->assistant_message_index = session.turn_assistant_message_index;
		session.goal_review_wait->ready = false;
		session.goal_background_work_seen_at = GetAppTimeSeconds();
		// Counted now, so the turn is not free when a new message, a pause or a restart replaces its review.
		session.goal_review_wait->charged_tokens = ChargeGoalWorkerTurn(app, session, chat, goal_id, session.goal_review_wait->charged_tokens);
		if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
		return true;
	}

	/// Gives the session back the turn its waiting review belongs to, so it is reviewed as if it had just completed.
	void RestoreWaitingGoalTurn(AcpSessionState& session)
	{
		if (!session.goal_review_wait) return;
		const AcpSessionState::GoalReviewWait& wait = *session.goal_review_wait;
		session.goal_turn_kind = wait.goal_turn_kind;
		session.goal_review_user_prompt = wait.user_prompt;
		session.turn_user_message_index = wait.user_message_index;
		session.turn_assistant_message_index = std::max(session.turn_assistant_message_index, wait.assistant_message_index);
	}

	void ContinueCompletedTurn(AppState& app,
	                           AcpSessionState& session,
	                           ChatSession& chat,
	                           CefRefPtr<CefBrowser> browser,
	                           bool continue_goal_loop,
	                           const std::string& completed_goal_turn_kind,
	                           bool completed_review_turn,
	                           const std::string& goal_id)
	{
		if (session.local_stop_pending || session.remote_stop_pending) return;
		const std::string owner_chat_id = GoalOwnerChatId(chat);
		const ChatSession* owner = GoalOwnerChat(app, chat);
		if (owner != nullptr && session.goal_command_revision != owner->goal_command_revision)
		{
			ClearGoalReviewState(session);
			session.goal_turn_kind.clear();
			return;
		}
		if (!continue_goal_loop)
		{
			ClearGoalReviewState(session);
			session.goal_turn_kind.clear();
			if (!session.queued_user_prompts.empty())
			{
				(void)uam::DrainNextQueuedAcpUserPrompt(app, session, chat);
			}
			return;
		}
		if (Goal* active_goal = GoalService::FindActiveGoal(app, owner_chat_id); active_goal != nullptr && GoalService::IsProviderManaged(*active_goal))
		{
			const std::string provider_goal_id = active_goal->id;
			ClearGoalReviewState(session);
			session.goal_turn_kind.clear();
			if (chat.provider_id == uam::provider_ids::kCodexCli && CodexGoalOwnsNativeTurn(session, chat, session.session_id))
				return;
			// A completed chat turn does not prove a provider goal has completed or been verified.
			AppendGoalLoopDiagnostic(session, "provider_managed_turn_complete_unverified", provider_goal_id);
			if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
			if (!session.queued_user_prompts.empty())
			{
				(void)uam::DrainNextQueuedAcpUserPrompt(app, session, chat);
			}
			if (browser)
			{
				uam::PushStateUpdateIfChanged(browser, app);
			}
			return;
		}

		if (completed_review_turn)
		{
			AppendGoalLoopDiagnostic(session, "complete_review_turn", goal_id, MessageTextForGoalReview(chat, session.turn_assistant_message_index));
			if (!HandleGoalReviewCompletion(app, session, chat, browser))
			{
				if (!goal_id.empty())
				{
					GoalService::RecordBlocker(app, owner_chat_id, goal_id, "Goal reviewer turn completed but could not be consumed.", kDecisionSourceFallback);
					if (ChatSession* owner = GoalOwnerChat(app, chat); owner != nullptr) SaveChatQuietly(app, *owner);
					if (browser)
					{
						uam::PushStateUpdateIfChanged(browser, app);
					}
				}
				ClearGoalReviewState(session);
			}
			if (!session.processing && session.goal_turn_kind == completed_goal_turn_kind)
			{
				session.goal_turn_kind.clear();
			}
			if (!session.queued_user_prompts.empty())
			{
				(void)uam::DrainNextQueuedAcpUserPrompt(app, session, chat);
			}
			return;
		}

		if (!session.queued_user_prompts.empty())
		{
			if (!session.processing && session.goal_turn_kind == completed_goal_turn_kind)
			{
				session.goal_turn_kind.clear();
			}
			(void)uam::DrainNextQueuedAcpUserPrompt(app, session, chat);
			return;
		}

		std::string turn_kind = completed_goal_turn_kind;
		if (!HoldGoalReviewForBackgroundWork(app, session, chat, completed_goal_turn_kind))
		{
			if (session.goal_review_wait) turn_kind = session.goal_review_wait->goal_turn_kind;
			RestoreWaitingGoalTurn(session);
			ScheduleGoalReviewAfterSuccessfulTurn(app, session, chat, browser);
			session.goal_review_wait.reset();
		}
		if (!session.processing && session.goal_turn_kind == turn_kind)
		{
			session.goal_turn_kind.clear();
		}
	}
}

bool RunWaitingGoalReviewIfReady(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser, double now_seconds)
{
	if (GoalBackgroundWorkIsLive(session)) session.goal_background_work_seen_at = now_seconds;
	if (!session.goal_review_wait || session.goal_resume_suppressed || session.reconnect_pending || session.recovering_remote_turn ||
	    session.recovering_remote_process || session.turn_checkpoint_commit_pending || GoalBackgroundWorkIsLive(session) || AcpStopInProgress(app, chat.id)) return false;
	if (session.running)
	{
		if (!CanQueueGoalInternalPrompt(session) || GoalBackgroundWorkJustEnded(session, now_seconds)) return false;
	}
	// The provider exited during the wait. Its helper process on another host may still be there; only a confirmed exit is safe to follow.
	else if (AcpSessionHasActiveTurn(session) || !session.queued_user_prompts.empty() || session.queue_held ||
	         (chat.execution_host_id != uam::execution_hosts::kLocalHostId && (chat.remote_process_exists || chat.remote_turn_reconnect_pending))) return false;
	const std::string goal_id = session.goal_review_wait->goal_id;
	session.goal_review_wait->ready = true;
	ContinueCompletedTurn(app, session, chat, browser, true, "", false, goal_id);
	return true;
}

// ponytail: fixed window; a failing disk rarely recovers faster, and the turn's rollback point is all that is lost.
constexpr double kCheckpointMetadataRetrySeconds = 10.0;

bool PollTurnCheckpointTasks(AppState& app, CefRefPtr<CefBrowser> browser)
{
	std::vector<AsyncTurnCheckpointTask> completed;
	for (std::size_t index = 0; index < app.turn_checkpoint_tasks.size();)
	{
		AsyncTurnCheckpointTask& task = app.turn_checkpoint_tasks[index];
		if (task.state == nullptr || !task.state->finished.load(std::memory_order_acquire))
		{
			++index;
			continue;
		}
		completed.push_back(std::move(task));
		app.turn_checkpoint_tasks.erase(app.turn_checkpoint_tasks.begin() + static_cast<std::ptrdiff_t>(index));
	}
	if (completed.empty())
	{
		return false;
	}

	for (AsyncTurnCheckpointTask& task : completed)
	{
		task.worker.reset();
		AcpSessionState* session = FindAcpSessionForChat(app, task.chat_id);
		ChatSession* chat = ChatDomainService().FindChatById(app, task.chat_id);
		if (task.kind == AsyncTurnCheckpointTaskKind::Preflight)
		{
			app.worktree_operation_chat_ids.erase(task.chat_id);
			if (session != nullptr)
			{
				session->turn_checkpoint_preflight_pending = false;
				const bool same_turn_waiting = session->turn_serial == task.turn_serial && session->processing && !session->queued_prompt.empty();
				session->turn_checkpoint_eligible = same_turn_waiting && task.state->eligible;
				session->turn_start_head_sha = same_turn_waiting ? task.state->head_sha : std::string();
				session->turn_checkpoint_preflight_due = !same_turn_waiting;
				if (same_turn_waiting && chat != nullptr)
				{
					// On the message at once, saved as it is sent: a turn that is stopped, or cut off by quitting, never reaches its end.
					session->turn_start_head_sha = RecordTurnStartHead(*session, *chat);
					(void)SendQueuedPromptIfReady(app, *session, *chat);
				}
			}
			continue;
		}

		app.worktree_operation_chat_ids.erase(task.chat_id);
		if (chat == nullptr) continue;
		// The commit already exists. Recording it on its message is retried for a bounded time only, so a chat
		// that cannot be read or saved does not hold its worktree gate (and its next turn) forever.
		const auto retry_metadata = [&](const char* status)
		{
			const double now = GetAppTimeSeconds();
			if (!task.metadata_retry_until_s) task.metadata_retry_until_s = now + kCheckpointMetadataRetrySeconds;
			if (now >= *task.metadata_retry_until_s) return false;
			app.status_line = status;
			app.worktree_operation_chat_ids.insert(task.chat_id);
			app.turn_checkpoint_tasks.push_back(std::move(task));
			return true;
		};
		const bool hydrated = ChatRepository::HydrateChatMessages(app.data_root, *chat);
		if (!hydrated)
		{
			if (retry_metadata("Checkpoint metadata is waiting for chat history to load.")) continue;
			app.status_line = "Automatic turn checkpoint failed.";
		}
		const bool same_message = hydrated && task.assistant_message_index >= 0 &&
		                          task.assistant_message_index < static_cast<int>(chat->messages.size()) &&
		                          chat->messages[task.assistant_message_index].created_at == task.expected_message_created_at;
		if (!task.state->ok) app.status_line = uam::strings::NonEmptyOrFallback(task.state->message, "Automatic turn checkpoint failed.");
		const bool record_checkpoint = task.state->ok && task.state->changed;
		if (same_message && (record_checkpoint || !task.state->head_sha.empty()))
		{
			Message& message = chat->messages[task.assistant_message_index];
			const std::string previous_sha = message.checkpoint_sha;
			const std::string previous_parent = message.checkpoint_parent_sha;
			const std::string previous_head = message.workspace_head_sha;
			if (record_checkpoint)
			{
				message.checkpoint_sha = task.state->checkpoint_sha;
				message.checkpoint_parent_sha = task.state->parent_sha;
			}
			message.workspace_head_sha = task.state->head_sha;
			if (!ChatRepository::SaveChat(app.data_root, *chat))
			{
				message.checkpoint_sha = previous_sha;
				message.checkpoint_parent_sha = previous_parent;
				message.workspace_head_sha = previous_head;
				if (retry_metadata("Checkpoint details could not be saved; UAM will retry.")) continue;
				app.status_line = "Automatic turn checkpoint failed.";
			}
		}
		// The recorded checkpoint belongs to its message; continuation belongs to its completed turn.
		if (session == nullptr || session->turn_serial != task.turn_serial || session->processing || session->manual_compaction_pending)
		{
			continue;
		}
		session->turn_checkpoint_commit_pending = false;
		if (task.cancelled)
		{
			continue;
		}
		session->goal_resume_suppressed = false;
		ContinueCompletedTurn(app,
		                      *session,
		                      *chat,
		                      browser,
		                      true,
		                      task.completed_goal_turn_kind,
		                      task.completed_review_turn,
		                      task.goal_id);
	}
	return true;
}

bool PollPendingGoalIterations(AppState& app)
{
	bool changed = !app.pending_goal_iterations.empty();
	app.pending_goal_iterations.clear();
	// Runs on every poll, so it reads the chats and opens only one it changes.
	for (const ChatSession& chat : std::as_const(app.chats))
	{
		if (chat.active_goal_id.empty()) continue;
		AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
		if (session == nullptr || session->provider_id != uam::provider_ids::kCodexCli) continue;
		if ((!session->codex_goal_owner.goal_id.empty() || !session->codex_goal_pending_requests.empty()) &&
			(chat.imported_read_only || chat.approval_mode == "plan" || session->current_mode_id == "plan" ||
			 session->active_uam_agent_workspace_access != "write" || session->goal_review_turn))
		{
			const std::string id = chat.active_goal_id;
			(void)GoalService::UpdateGoalStatus(app, chat.id, id, GoalStatus::Paused);
			if (Goal* goal = GoalService::FindGoalById(app, chat.id, id); goal != nullptr)
				goal->last_diagnostic = "native_goal_mode_hold";
			SaveChatQuietly(app, app.chats.Edit(chat));
			changed = true;
		}
	}
	std::vector<std::string> ready_ids;
	for (const ChatSession& chat : std::as_const(app.chats))
	{
		if (chat.goal_pending_continuation_id.empty() || chat.active_goal_id != chat.goal_pending_continuation_id) continue;
		const AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
		if (session && session->goal_queue_admission_revision == chat.goal_command_revision &&
		    (session->goal_queue_admission == AcpSessionState::GoalQueueAdmission::PendingContinuation ||
		     session->goal_queue_admission == AcpSessionState::GoalQueueAdmission::HeldContinuation)) continue;
		if (AcpStopInProgress(app, chat.id) || (session != nullptr && (session->pending_compaction || AcpSessionHasActiveTurn(*session) || session->turn_checkpoint_commit_pending))) continue;
		const auto pending_goal = std::ranges::find(chat.goals, chat.goal_pending_continuation_id, &Goal::id);
		if (session != nullptr && pending_goal != chat.goals.end() && GoalContinuationMustWait(*session, *pending_goal)) continue;
		const bool iteration_busy = std::ranges::any_of(std::as_const(app.chats), [&](const ChatSession& candidate)
		{
			if (candidate.goal_owner_chat_id != chat.id) return false;
			const AcpSessionState* iteration = FindAcpSessionForChat(app, candidate.id);
			return iteration != nullptr && AcpSessionHasActiveTurn(*iteration);
		});
		if (!iteration_busy) ready_ids.push_back(chat.id);
	}
	for (const std::string& id : ready_ids)
	{
		ChatSession* chat = ChatDomainService().FindChatById(app, id);
		if (chat == nullptr) continue;
		const std::string goal_id = chat->goal_pending_continuation_id;
		std::string error;
		if (!ResumeGoal(app, id, goal_id, &error))
		{
			(void)GoalService::UpdateGoalStatus(app, id, goal_id, GoalStatus::Blocked);
			if (Goal* goal = GoalService::FindGoalById(app, id, goal_id)) { goal->last_diagnostic = error; GoalService::RecordDecision(*goal, DecisionAttribution::Fallback()); }
			(void)SaveChatQuietly(app, *chat);
		}
		changed = true;
	}
	return changed;
}

void CancelTurnCheckpointTasksForChat(AppState& app, std::string_view chat_id)
{
	for (AsyncTurnCheckpointTask& task : app.turn_checkpoint_tasks)
	{
		if (task.chat_id != chat_id)
		{
			continue;
		}
		task.cancelled = true;
		if (task.worker != nullptr)
		{
			task.worker->request_stop();
		}
	}
}

void StopTurnCheckpointTasks(AppState& app)
{
	for (AsyncTurnCheckpointTask& task : app.turn_checkpoint_tasks)
	{
		if (task.worker != nullptr)
		{
			task.worker->request_stop();
		}
	}
	for (AsyncTurnCheckpointTask& task : app.turn_checkpoint_tasks)
	{
		task.worker.reset();
		app.worktree_operation_chat_ids.erase(task.chat_id);
		if (AcpSessionState* session = FindAcpSessionForChat(app, task.chat_id); session != nullptr)
		{
			session->turn_checkpoint_eligible = false;
			session->turn_checkpoint_preflight_pending = false;
			session->turn_checkpoint_commit_pending = false;
		}
	}
	app.turn_checkpoint_tasks.clear();
}

bool RecordAcpTurnDuration(AcpSessionState& session, ChatSession& chat)
{
	const int assistant_index = session.current_assistant_message_index >= 0
	    ? session.current_assistant_message_index : session.turn_assistant_message_index;
	const double started = session.turn_started_time_s;
	session.turn_started_time_s = 0.0;
	const double now = GetAppTimeSeconds();
	if (!(started > 0.0 && now >= started) || assistant_index < 0 ||
	    assistant_index >= static_cast<int>(chat.messages.size()) ||
	    chat.messages[assistant_index].role != MessageRole::Assistant) return false;
	chat.messages[assistant_index].processing_time_ms = static_cast<int>(std::min((now - started) * 1000.0, 2147483647.0));
	return true;
}

void CompletePromptTurnAndHandleGoalLoop(AppState& app, AcpSessionState& session, ChatSession& chat, std::string_view lifecycle_state, CefRefPtr<CefBrowser> browser, bool continue_goal_loop)
{
	const std::string completed_goal_turn_kind = session.goal_turn_kind;
	const bool completed_review_turn = completed_goal_turn_kind == kGoalTurnKindReview ||
	                                   session.goal_review_turn ||
	                                   (!chat.goal_owner_chat_id.empty() &&
	                                    chat.goal_iteration_turn_kind == kGoalTurnKindReview);
	const std::string goal_id = !chat.goal_owner_chat_id.empty()
	                              ? chat.goal_iteration_goal_id
	                              : session.goal_review_goal_id;
	const int assistant_index = session.current_assistant_message_index >= 0
	                                ? session.current_assistant_message_index
	                                : session.turn_assistant_message_index;
	const bool checkpoint_eligible = session.turn_checkpoint_eligible;
	const std::string turn_start_head_sha = RecordTurnStartHead(session, chat);
	session.turn_checkpoint_eligible = false;
	session.turn_checkpoint_preflight_pending = false;
	(void)RecordAcpTurnDuration(session, chat);
	if (session.processing && lifecycle_state == kAcpLifecycleReady && continue_goal_loop)
		chat.last_stop_reason.clear();
	CompletePromptTurn(session, lifecycle_state);
	session.crash_restart_attempts = 0;
	session.reconnect_attempts = 0;
	session.reconnect_not_before_time_s = 0.0;
	if (continue_goal_loop && (checkpoint_eligible || !turn_start_head_sha.empty()) && ScheduleTurnCheckpointCommit(
	        app, session, chat, assistant_index, checkpoint_eligible, turn_start_head_sha, completed_goal_turn_kind, completed_review_turn, goal_id))
	{
		return;
	}

	ContinueCompletedTurn(app, session, chat, browser, continue_goal_loop, completed_goal_turn_kind, completed_review_turn, goal_id);
}

} // namespace uam::acp_detail
