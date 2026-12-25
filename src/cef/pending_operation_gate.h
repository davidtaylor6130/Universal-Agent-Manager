#pragma once

#include <string_view>

namespace uam::cef
{
	inline bool IsDeletion(std::string_view action)
	{
		return action == "deleteSession" || action == "deleteSessions" || action == "deleteFolder" || action == "deleteFolders";
	}

	/// <summary>
	/// Actions that add, move or take away chats and workspaces, or change which providers and hosts they use. A running
	/// deletion has recorded who keeps which history, so they wait for it. Work inside a kept chat never does.
	/// </summary>
	inline bool WaitsForRunningDeletion(std::string_view action)
	{
		static constexpr std::string_view actions[] = {
		    "createSession", "openNativeSessionChat", "moveChatWorkspace", "createFolder", "renameFolder", "rescanFolderChats",
		    "rebuildUnsortedWorkspaceFolders", "applyOrganizationAction", "importLocalChats", "exportLocalChats", "resolveLegacyChatImport",
		    "resolveStartupNativeImports", "assignSystemNativeImportWorkspace", "createChatWorktree", "discardChatWorktreeChanges",
		    "setProviderAvailability", "removeRemoteHost", "setStorageSettings", "retryPendingDeletion"};
		for (const std::string_view candidate : actions) if (action == candidate) return true;
		return IsDeletion(action);
	}

	/// <summary>
	/// The refusal for a bridge action blocked by a pending per-chat worktree operation or a running deletion; empty
	/// when the action may run. Reads, selection and runtime stops stay available throughout.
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
		if (workspace_deletion_pending && WaitsForRunningDeletion(action)) return "Wait for workspace deletion to finish.";
		return {};
	}

	/// <summary>
	/// Only one deletion can be recorded at a time. While an earlier one is unfinished, another deletion (or a folder
	/// rescan) says how to finish it instead of asking the user to wait for something that never finishes by itself.
	/// Everything else stays available.
	/// </summary>
	inline std::string_view UnfinishedDeletionRefusal(std::string_view action, bool deletion_unfinished)
	{
		return deletion_unfinished && (IsDeletion(action) || action == "rescanFolderChats")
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
