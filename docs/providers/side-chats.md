# Side chats

A side chat is a separate conversation for related work that retains its relationship to the originating chat. It does not automatically request a Git worktree or modify the parent conversation; workspace isolation is a separate explicit choice. UAM preserves its own side-chat relationship across providers. Provider-spawned subagents are a different mechanism and must not be confused with user-created side chats.

[Subagent history](agent-history.md) · [Workspaces](../workspaces/workspaces.md).

Return to main chat preserves the side conversation, Resume side chat reopens it, and Dismiss side chat is a distinct explicit close/discard action. Dismissing cleans up that side chat ahead of any earlier cleanup still pending once nothing still runs for it; side chats left over from a previous run are removed in the background, one per poll, after startup. The main conversation is reference context rather than silently shared execution history; these navigation choices must not automatically port workspace changes.

Opening a new side chat, resuming the existing one, returning to the main chat and dismissing the side chat all put the cursor in the message box of the chat that appears, so typing continues without a click or Tab, with one chat on screen or split panes. A draft already in that box keeps its text and typing continues at its end. Text typed after `/side` while the side chat is still being made moves into the side chat's message box when that box held nothing else; otherwise it stays with the main chat's draft. Enter does not send it to the main chat meanwhile. The cursor stays where it is when a dialog is open, or when the user has moved to another chat or control while the side chat was being made; after moving to another chat, the text typed so far stays in the main chat.

Side-chat reference context excludes quarantined partial compaction summaries while retaining completed summaries and ordinary conversation in proven saved order. If the selected parent history cannot distinguish those bytes safely, creation holds without changing the parent or creating a side conversation; loaded and paged history follow the same boundary.
