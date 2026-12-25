# Chat panes

Users can arrange multiple chats in a resizable split layout, with each pane retaining its own selected chat and Chat or Terminal view. Keyboard focus follows the intended pane and open dialogs take precedence over composer shortcuts. Reopening the application restores the saved layout without starting new provider work merely because a pane becomes visible.

A visible pane that is not focused stays live: while its turn runs, newly committed messages load as they arrive, and completion settles the final transcript without the user clicking the pane.

In a pane too short for everything above the message box, such as a top and bottom split in a small window, those notices, held messages and requests scroll as one area, starting at the first one. The message box stays in place below them, and in a pane under 400 pixels high a long draft scrolls after a few lines while they are shown, so buttons such as **Restore worktree** stay in reach.

[Shared interaction](../ui/interaction.md) · [Persistence](../architecture/app-state-persistence.md).
