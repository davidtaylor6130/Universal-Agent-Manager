#pragma once

#include <string_view>

namespace uam::cef
{
	/// <summary>
	/// The refusal for a bridge action blocked by a pending per-chat worktree operation or the app-wide workspace
	/// deletion; empty when the action may run. Reads, selection and runtime stops stay available throughout.
	/// </summary>
	inline std::string_view PendingOperationRefusal(std::string_view action, bool chat_has_worktree_operation, bool any_worktree_operation, bool workspace_deletion_pending, bool chat_awaits_deletion = false)
	{
		const bool is_runtime_stop = action == "cancelAcpTurn" || action == "stopAcpSession" || action == "cancelChatTitle" || action == "cancelVcsRequest";
		const bool is_cached_history_read = action == "getChatMessages" || action == "getToolCallContent" || action == "getAttachmentImagePreview";
		// Selecting a chat changes no chat data, so neither gate refuses the click.
		const bool is_selection = action == "selectSession";
		if (workspace_deletion_pending && is_cached_history_read && chat_has_worktree_operation) return "Chat deletion is in progress.";
		// A rejected deletion's chats stay fenced until another try deletes them: nothing will "finish" before then.
		if (chat_awaits_deletion && !is_runtime_stop && !is_cached_history_read && !is_selection) return "This chat is waiting to be deleted. UAM tries again when it restarts, or when you choose Try again in the notification.";
		if ((!is_runtime_stop && !is_cached_history_read && !is_selection && chat_has_worktree_operation) ||
		    (any_worktree_operation && (action == "deleteFolder" || action == "deleteFolders" || action == "rescanFolderChats")))
			return "Wait for the chat worktree operation to finish.";
		// Read-only queries and unrelated runtime cancellation stay available during disk work.
		if (workspace_deletion_pending && !action.starts_with("get") && !action.starts_with("list") && !is_selection && !is_runtime_stop)
			return "Wait for workspace deletion to finish.";
		return {};
	}

	/// <summary>
	/// Only one deletion can be recorded at a time. While an earlier one is unfinished, another deletion (or a folder
	/// rescan) says how to finish it instead of asking the user to wait for something that never finishes by itself.
	/// Everything else stays available.
	/// </summary>
	inline std::string_view UnfinishedDeletionRefusal(std::string_view action, bool deletion_unfinished)
	{
		return deletion_unfinished && (action == "deleteSession" || action == "deleteSessions" || action == "deleteFolder" ||
		        action == "deleteFolders" || action == "rescanFolderChats")
		    ? "An earlier deletion is not finished. Choose Try again in its notification on the computer running UAM, then repeat this." : std::string_view{};
	}

	/// <summary>
	/// Actions only a person takes in a chat, on the desktop or the phone: each renews that chat's UAM tool access.
	/// Terminal keystrokes renew it in their own handler, once one is submitted. Automations, wake-ups and goal turns do not come through the bridge.
	/// </summary>
	inline bool IsUserChatActivity(std::string_view action)
	{
		return action == "sendAcpPrompt" || action == "retryFailedMessage" || action == "manageQueuedAcpPrompt" || action == "resumeQueuedAcpPrompts" ||
		       action == "steerCliTerminal" || action == "compactAcpSession" || action == "submitManagedSubagentFollowup" ||
		       action == "resolveAcpPermission" || action == "resolveAcpUserInput" || action == "submitSecretRequest" ||
		       action == "setGoal" || action == "resumeGoal" || action == "updateGoalObjective";
	}
}
