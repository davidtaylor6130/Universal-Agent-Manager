# Branching

Branching creates a separate conversation from a chosen point without changing the original. UAM owns the branch relationship and supplies the required context when native branching is unavailable; compacted context must stay compacted rather than replaying superseded history. Conversation branching and Git branch/worktree isolation are separate choices. An empty chat should create a new chat instead of a historical branch. An unedited branch from a blank historical message needs retained file or skill context, as a blank revised message does; the browser preview applies the same rule. A Git branch chosen in the composer before the first user message is kept pending and created when that message is sent; native branching refuses any point that is not a user message.

When the chat works in its own Git worktree, the branch gets a new worktree that starts from the commit the original was on when that message was sent, including commits the agent made itself. Uncommitted files that no checkpoint holds are not carried over. Chats from before UAM recorded this, and turns run in CLI View, may have no exact record; the branch then starts from the last recorded commit before the message, and the status line says that commits made just before it may be missing.

Retained originals must stay readable in the new conversation. If a required original cannot be verified during preparation, creation refuses without changing the source chat. This retention rule does not establish native-original input delivery or provider continuation support.

[Workspaces](../workspaces/workspaces.md) · [Current branching evidence](../reference/architecture/chats-imports-workspaces.md).
