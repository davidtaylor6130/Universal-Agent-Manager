# Version Control

Version Control settings configure the supported Git and SVN connections and UAM’s optional local snapshot behaviour. These systems have separate purposes and switches: provider conversations, Git worktree isolation, local checkpoints and publication to an upstream repository are not the same operation. Local snapshot settings must not silently change remote Git behaviour or authorize an SVN commit. The existing commit panel stays in V5 and gains the SVN history and update David requested for V5.1 and the [branch merge](../../changes/commits.md#branch-merge) he approved for V5.3.0 (Git first; SVN after its design is approved); other dedicated VCS panels remain outside this release slice ([recorded scope](../../architecture/decisions.md#existing-vcs-panel)).

Branch listing, creation and switching work for both systems in the same places, the composer, the new-chat dialog's starting branch and the sidebar, each in its own model ([Git](git.md) branches and worktrees, [SVN](svn.md) folders in the repository's layout); what a system or workspace cannot do is greyed with the reason.

Settings edits remain a draft until Save succeeds. An unsaved-changes leave prompt clears when a successful save makes the draft clean, without resuming the earlier navigation request; a subsequent navigation request leaves directly. Discard and leave is unavailable while a save is in progress. A failed save retains the draft and any open leave prompt, and makes Discard and leave available again.

## Folders with both Git and SVN

A folder is in conflict when it is an SVN working copy and the same folder, or any folder around it, is also a Git repository. UAM does not guess which one the work belongs to. A warning names the `.git` and `.svn` paths and says UAM does not know which to follow; it appears above the composer, in the [commit panel](../../changes/commits.md) and in the desktop [New chat](../../chat/new-chat.md#starting-branch) dialog, and stays until it is answered. Until then the commit panel offers neither system, no [chat changes](../../changes/changes.md) starting point is recorded, and a chat that needs its own copy or an SVN update first does not start: its message is kept and the reason names both paths.

**Choose** opens one popup with three answers, and one click saves:

- **Git**: branches, commits and isolated chats use the Git repository; SVN is left alone, including Update before new chat.
- **SVN**: Update and commits use the working copy, and an isolated chat gets the [local snapshot](local-snapshots.md); Git is left alone.
- **SVN through Git**: connects the two with [SVN through Git](svn.md) for that folder. If Automatic isolation is off, this also turns it on, and the popup says so. It is available only for folders on this computer. Creating the first mirror of a large repository can take long; stopping the launch stops it, and the next send starts it again.

The choice is remembered for that working copy on that computer and covers every folder inside it. The commit panel shows the followed system with **Change**. In Version Control settings, **Folders with both Git and SVN** lists the remembered Git and SVN choices, where each can be switched or forgotten so UAM asks again; those edits use the page's Save and Discard. SVN through Git appears under its own heading instead, and turning it on there replaces an earlier Git or SVN choice. A new choice applies to new chats and to chats that work in the folder itself; a chat that already has its own copy keeps it and ports back to the system it came from.

There is nothing to ask when only Git or only SVN is enabled, because UAM then follows the enabled one, or when a Git repository sits inside an SVN working copy, because the nearer repository owns its files. An empty `.git` folder is not a repository. On an SSH host the files alone decide whether there is a conflict, so the question appears even when the host has no SVN client; Git and SVN are then the two answers, and an SSH chat that follows SVN works in the folder itself. Its helper must be able to inspect folders safely, otherwise the commit panel asks for the helper update.

The choice is made in the desktop app; the phone companion shows the same refusal and cannot change version-control settings.

**Implementation: Needs verification.** The conflict rule, the saved choice, launch, snapshot, commit and SSH behaviour have native tests with real Git and SVN on Linux, and the warning, popup and settings have frontend tests. macOS and Windows operation has not been checked.

## Adapters

Builds with the opt-in `UAM_ENABLE_VCS_ADAPTERS` [build flag](../../build-flags.md) add an Adapters section, which lists the external version-control adapters the person registered under the [adapter protocol](../../reference/vcs-adapter-protocol.md#registration-and-trust). Add adapter asks for a name, the program's full path and its arguments, one per line, where a blank line is an empty argument; UAM never searches `PATH` for it and never takes one from a repository, chat or agent. Names are compared without regard to ASCII letter case only, and names, paths and arguments may not contain invisible or direction-changing characters. The approval covers the program's own folder and, for an interpreter command whose first argument is a script, the script's folder; an interpreter in a shared system folder is covered by its own hash instead of its folder. Registration is refused when the program (or the file a link to it points at), any absolute argument or a covered folder lies inside a workspace, when a covered folder is shared with other programs ([interim list](../../documentation-review.md#extension-adapters)), and when a covered folder holds a link, anything other than files and folders, more than 2,000 files or more than 256 MiB. Review and allow shows the exact command, the program and then one argument per line, and the folders the approval covers; when an adapter cannot be allowed, its row shows the reason as a warning line and the disabled button carries the same reason; allowing records a SHA-256 over the command line, the program and every file in those folders, and any change to them shows the adapter as changed until it is allowed again. Reading those files happens off the interface thread; the list reuses the last result while no covered file's path, size or modification time changed, and allowing always reads every file. Remove asks first. Registration happens at once, without Save, so the page's unsaved-changes prompt does not cover it. Version 1 is local and read-only, and UAM does not launch adapters yet.

- [Git](git.md)
- [SVN](svn.md)
- [Local snapshots](local-snapshots.md)
- [Workspaces](../../workspaces/workspaces.md)
