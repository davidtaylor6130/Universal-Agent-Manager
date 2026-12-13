# Version Control

Version Control settings configure the supported Git and SVN connections and UAM’s optional local snapshot behaviour. These systems have separate purposes and switches: provider conversations, Git worktree isolation, local checkpoints and publication to an upstream repository are not the same operation. Local snapshot settings must not silently change remote Git behaviour or authorize an SVN commit. The existing commit panel stays in V5 and gains the SVN history and update David requested for V5.1; other dedicated VCS panels remain outside this release slice ([recorded scope](../../architecture/decisions.md#existing-vcs-panel)).

Settings edits remain a draft until Save succeeds. An unsaved-changes leave prompt clears when a successful save makes the draft clean, without resuming the earlier navigation request; a subsequent navigation request leaves directly. Discard and leave is unavailable while a save is in progress. A failed save retains the draft and any open leave prompt, and makes Discard and leave available again.

## Adapters

The Adapters section lists the external version-control adapters the person registered under the [adapter protocol](../../reference/vcs-adapter-protocol.md#registration-and-trust). Add adapter asks for a name, the program's full path and its arguments, one per line; UAM never searches `PATH` for it and never takes one from a repository, chat or agent. Registration is refused when the program, a script named in the arguments or the adapter's folder lies inside a workspace, or when that folder is shared with other programs ([interim list](../../documentation-review.md#extension-adapters)). Review and allow shows the exact command and the folder the approval covers; allowing records a SHA-256 over the command line, the program and every file in that folder, and any change to them shows the adapter as changed until it is allowed again. Remove asks first. Registration happens at once, without Save, so the page's unsaved-changes prompt does not cover it. Version 1 is local and read-only, and UAM does not launch adapters yet.

- [Git](git.md)
- [SVN](svn.md)
- [Local snapshots](local-snapshots.md)
- [Workspaces](../../workspaces/workspaces.md)
