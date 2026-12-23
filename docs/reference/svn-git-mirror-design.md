# Design note: SVN through a Git mirror that UAM owns

**Status:** design and throwaway spike for [issue #521](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/521), with the [first slice](#proposed-slices) now in the product as a service that nothing in the app calls yet: [`SvnGitMirrorService`](../../src/app/svn_git_mirror_service.h) creates and attaches the mirror, maps the ignore rules and pulls, staging only the paths each revision's `svn diff --summarize --xml` names. Its real-SVN tests are POSIX only. Publish is in the same service (`PublishSvnGitBranch`): the checks before writing, one revision per commit with the journal and recovery, the stop when SVN is ahead, a new branch's `svn copy` (only the default source, the revision the branch starts from; trunk HEAD as a source is not offered yet), the `UAM-Git-Commit` fallback when a hook refuses revision properties, the rewrite check for new files using the auto-props SVN would apply (inherited and own `svn:auto-props`, and the client's `[auto-props]` when enabled), settling a commit that failed for any reason but out-of-date from SVN's own record before reporting it (a lost reply may still have committed), commits and copies that run to their end with no time limit, and the approval rule as a callback the caller must supply for an agent's request below YOLO. Recovery does not yet check whether an interrupted publish's `svn` is still running (the process id and start time the journal should record); it relies on the bridge's SVN lock and `svn cleanup`. The third slice connects it to the app: **SVN through Git** in VCS Settings turns the mode on per workspace folder; a new chat in such a workspace gets, as its UAM-managed repository, a shared clone of the mirror (objects borrowed, nothing copied from the checkout) with the mirror as its remote `svn`, and its worktree starts at the checkout's committed revision with `svn/<path>` as upstream; the commit panel's **Pull from SVN** and **Publish to SVN** act on the chat's branch, the Publish dialog listing every commit and its files; and agents request either through the `svn_pull`, `svn_publish_preview` and `svn_publish` UAM tools, with the approval card below YOLO. Publishing a chat's branch as a new SVN branch is not offered in the panel or the tools yet, SSH workspaces are not supported, and nothing here is accepted. [David's decisions of 2026-11-23](../documentation-review.md#svn-through-git) set the frame: UAM builds and owns the Git mirror (no `git svn`, so no Perl SVN bindings), pulling SVN changes is always explicit and one-way, and a new SVN branch copies from the working copy's URL and revision by default, with an editable message UAM writes ([#520 decision](../documentation-review.md#svn-branch-creation)). His answers of the same day to this note's questions are [recorded below](#decisions), together with the rule that [every change to SVN needs the person's approval](#approval-for-changes-to-svn). The spike script is [`tools/svn-git-mirror-spike/spike.py`](../../tools/svn-git-mirror-spike/spike.py); its results are [below](#spike-results).

## What the person and the agents see

Turning the mode on for an SVN workspace gives each chat an ordinary Git worktree on its own branch. Agents use plain Git: status, diff, commit, branch, rebase. Two UAM actions cross over to SVN. The person can start either; an agent can request either, and each request waits for the person's approval:

- **Pull from SVN** brings new SVN revisions into the mirror. It never writes to SVN and never touches a chat's branch, worktree or uncommitted files.
- **Publish to SVN** turns a branch's new Git commits into SVN commits, one revision per commit, in order, with the original messages. A new Git branch is first created as an SVN branch with `svn copy`. Publishing records its own revisions in the mirror, but never brings in anyone else's: when SVN has newer revisions, Publish stops and asks the person to Pull first.

The person's own SVN checkout is never modified by either action. It stays at its revision with its local edits until the person updates it with the existing commit panel **Update**.

## Approval for changes to SVN

[David's rule of 2026-11-23](../providers/permissions/permissions.md#remote-commits) covers every action that permanently commits somewhere other than the person's computer, here every `svn commit` from Publish and every `svn copy` to a repository URL that creates a branch. By default each one needs the person's explicit approval in every permission level below YOLO, which has no checks (David, 2026-12-01). Each approval names the SVN path and shows the commit, or the branch with the default message for a copy. **Decided by David, 2026-12-15:** the person's own Publish or SVN branch creation, from a control that shows the SVN path and the commits (or the copy and its message), is itself that approval, with no extra card; the approval card is only for what an agent requests. Only a hidden advanced setting may turn the rule off. Pull commits nothing to SVN, but an agent's request to pull still waits for approval, as David decided; a Pull the person starts needs none. **Decided by David, 2026-12-15:** an agent's Publish of several commits asks once, on one card that lists every commit (subject and files) with the SVN path; approving publishes exactly that list in order, and if the list changes before publishing (new commits, a rebase) UAM asks again. YOLO still has no checks ([documentation review](../documentation-review.md#svn-through-git)). The approved identity is the exact commit list and the SVN path, checked in the mirror under its lock before anything is written: a chat's branch is fetched under a ref of that chat's own (`refs/uam-svn/chats/<chat id>`), the list is the mirror's own, and nothing in the chat's repository (its remote refs or settings) decides it. The dialog and the card read each commit from the mirror too, exactly as it will be published. A card that cannot show the whole list, every commit and every file within its limit, is not shown; the agent publishes the preview's first few instead, while the rest of the previewed list must still be unchanged.

## Layout

| Part | Where | Purpose |
|---|---|---|
| Mirror repository | `<data-root>/svn-mirrors/<hash of the repository root URL and UUID>/mirror.git` (bare) | One per repository root URL and UUID, shared by every workspace checked out through that URL, each at its own revision. The UUID alone would merge copies made with `svnsync`, which share it, so the root URL is part of the key; the URL's scheme and host are compared without regard to case. A repository reached by two different URLs therefore gets two mirrors. Holds every imported revision and every chat branch. Not inside the SVN checkout: a `.git` there would make [`FindNearestVcsRoot`](../architecture/vcs-boundaries.md) treat the workspace as Git. |
| Bridge checkout | `<mirror>/bridges/<hash of the SVN path>` | A private SVN checkout of one repository path (trunk, or one branch) that is also a work tree of the mirror with its own index. Only UAM uses it, so it never holds anyone's uncommitted work. Pull updates it; publish replays commits in it. A hash names it, so two SVN paths can never share one. |
| Upstream ref | `refs/uam-svn/upstream/<SVN path>` | One Git commit per SVN revision that changed that path. Each path segment is percent-encoded (`branches/chat%20branchy%201%2E0`), because SVN allows names Git refs do not. Chat branches start from it and rebase onto it. |
| Revision map | `<mirror>/revmap.jsonl`, append-only, synced per line | The authority: SVN revision ↔ Git commit, per path, and which Git commit a published revision came from. |
| State file | `<mirror>/state.json`, replaced atomically | The last revision each path has been checked up to, including revisions that did not change it, and the paths left out because [Git keeps their name for itself](#pull-explicit-one-way). |
| Publish journal | `<mirror>/publish-journal.json`, replaced atomically | The commit being published, its parent and the revision the bridge is at, written before the commit. It is removed once the mirror has recorded the result, or, when someone else's revision came first, kept as waiting for a Pull with the commit's revision, and removed by the Pull that maps it. When SVN no longer has the path, the next action removes it, so other paths never wait for it. |
| Ignore rules | `mirror.git/info/exclude` | SVN's ignore rules as Git patterns, shared by every worktree and never published. |

Every imported revision is written in one order: the Git commit object, the revision-map line, the upstream ref (with an old-value check), then the state file. Before every pull and publish, UAM compares each upstream ref with the last revision-map entry for its path. A ref one step behind, or missing when the path has only its first entry (a stop while the path was being attached), is the trace of a stop between the map line and the ref, and is moved forward; a missing state entry is rebuilt from the map. Any other difference means something else moved the ref, for example an agent's `git update-ref` in its worktree, which shares the repository; UAM then refuses with one line ("The mirror of trunk was changed outside UAM, so nothing was pulled or published.") rather than trusting it, because a ref moved onto a chat's branch would make its commits look already published.

One mirror operation (pull, publish, branch creation) runs at a time per mirror, under a lock owned like the existing workspace leases. There is also one publish journal per mirror: while it holds an interrupted publish, or a publish waiting for a Pull, nothing is published or copied to SVN on any path, and the refusal names the path to pull. Recovery of an interrupted publish runs before every pull, publish and branch copy while the journal shows a publish in progress, so a publish whose `svn` is still running is settled by the first action after it ends. Chat worktrees stay usable throughout, because none of these operations writes to them.

## Creating the mirror

The mirror starts at the checkout's own revision, not at HEAD, so the chat sees what the person sees. The first commit is the repository content at that revision, not the checkout's working files:

- **Exactly SVN's versioned files.** The bridge's file list comes from `svn info -R`, not from ignore rules, so a versioned file that matches an ignore pattern (a committed `keep.o`) is included and unversioned or ignored files are not.
- **Keywords unexpanded.** An `svn:keywords` file is staged as the repository stores it (`$Id$`), otherwise every revision would change `$Id: … $` lines in Git and cause needless rebase conflicts. SVN still treats the contracted bridge file as unmodified.
- **The person's uncommitted SVN edits stay in their checkout.** New chats start from the clean committed revision; uncommitted edits are not copied into them, unlike the managed snapshot today.

History before the checkout's revision is not imported; Git log starts there. A second workspace of the same repository attaches to the same mirror at its own revision. When the mirror has checked the path up to that revision or beyond (the state file's revision for the path is at least the workspace's), its chats start from the commit mapped to the newest revision of the path at or below it. Otherwise UAM imports the workspace's revision as one more starting commit without a parent, held by a ref of its own (`refs/uam-svn/start/<SVN path>/r<revision>`) and kept out of the path's revision map, so the upstream ref check is unaffected. Publish refuses such a chat's branch until the chat rebases it onto the upstream ref in its own worktree (`git rebase --onto`), where a conflict is an ordinary Git conflict; UAM never rewrites a chat's branch itself. A Pull in one workspace moves the shared upstream ref, which every workspace's chats then see; each integrates when it chooses. Each later revision becomes its own commit, authored as the SVN user (`name <name@repository-UUID>`) at the revision's date, with the SVN message followed by `UAM-SVN-Revision:` and `UAM-SVN-Path:` trailers.

A chat keeps the SVN path it was made on. UAM notes that path in the chat's own repository when it makes the chat, and State, Pull and Publish use it; the workspace's checkout only says which repository (root URL and UUID) it is. Switching the checkout to another branch (`svn switch`) therefore changes where new chats start, never where an existing chat pulls from or publishes to. A chat branched from a message of another chat gets its own shared clone of the same mirror on the parent's SVN path, with the parent's commit at that message to start from, the same `svn` remote, upstream and ignore rules, so it pulls and publishes like any other chat and does not need the parent's repository afterwards. A chat from before UAM noted the path follows its branch's Git upstream, which was set to the same path when it was made. The Publish dialog or card always shows the path, and the mirror checks that it is still the one shown before writing.

For a workspace with this mode on, the mirror replaces the [managed local snapshot](../settings/version-control/local-snapshots.md): chats get mirror worktrees instead of snapshot copies.

## Ignore rules

SVN matches ignore patterns against an item's name only. The translation into `info/exclude` is:

| SVN rule | Git exclude line | Covers |
|---|---|---|
| `svn:ignore` pattern `p` on folder `d` | `/d/p` | Direct children of `d` only |
| `svn:global-ignores` pattern `p` on folder `d` (SVN 1.8+) | `/d/**/p` (`p` at the root) | Every descendant of `d` |
| Inherited `svn:global-ignores` from above the checkout | `p` | Everything |
| The client's `global-ignores` (from the SVN configuration, else SVN's default list) | `p` | Everything |
| A pattern containing `/` | dropped | SVN never matches it |
| A pattern starting with `#` or `!` | escaped with `\` | Git would read it as a comment or negation |

The folder part `d` is written literally: `*`, `?`, `[` and `\` in a folder name are escaped, so `lib[1]` means that folder and not `lib1`.

Git's exclude list is a convenience that stops agents adding ignored files by accident. SVN stays the authority: before publishing, UAM adds each new folder with `--depth empty` from the top down, checking each with `svn status --no-ignore`, then checks each new file the same way, and refuses the publish if any is ignored. This check is required because an explicit `svn add` adds an ignored file without complaint, and because SVN reports nothing about ignored files inside a new unversioned folder until the folder is added. The rules are rewritten after every pull, since `svn:ignore` is versioned.

Known differences in the patterns themselves: Git applies `core.ignoreCase` on macOS and Windows while SVN matching is case-sensitive, so Git ignores more there, and SVN's bracket and escape rules inside a pattern differ slightly from Git's, so either side can occasionally match a name the other does not. The SVN check before each commit decides in every case.

## Pull (explicit, one-way)

Pull lists the revisions that changed the mirrored path since the last one checked (`svn log -q` on the path), then, oldest first, updates the bridge to each revision, stages the exact versioned file set and records it in the order above. It writes nothing to SVN, and nothing outside the bridge, the upstream ref, the revision map, the state file and `info/exclude`. A chat brings the new revisions into its branch with an ordinary `git rebase` onto the upstream ref, in its own worktree, where a conflict is a normal Git conflict the agent or the person resolves. (A merge would also bring them in, but publish only accepts a linear branch.)

The spike stages the whole file list for each revision. The product stages only the paths SVN's summary of the revision (`svn diff --summarize --xml` between the path at the last mapped revision and the path at the new one) names, because the full listing costs time in proportion to the tree size for every revision. It does not use `svn update`'s own report: that is in the console code page on Windows, and an update retried after a stop reports only what the stopped one had not yet applied. A marker file is written before the bridge moves between revisions and removed once its commit is recorded; an operation that finds it cleans the bridge up, returns it to the last mapped revision and restages it in full. A bridge an interrupted `svn` left locked is cleaned up (`svn cleanup`) and the step retried once, and an attach that stopped during its checkout completes that checkout rather than fetching it again. Git's own lock files (`config.lock`, a ref's or an index's `.lock`) that a killed Git left in the mirror are removed at the start of the next operation, because Git refuses every later step while one is there; on macOS and Linux they stay while any running process still names the mirror. Files are staged byte for byte (`git hash-object --no-filters`), so a committed `.gitattributes` never converts them. Process output is streamed without the capture limit. Checkouts and updates have no overall time limit, but stop when the caller cancels or after ten minutes without output (a server that stopped answering), so they never hold the mirror's lock until UAM quits. Keyword files are contracted locally and checked against SVN's checksum of the stored text; a file that does not match, such as one committed with keyword-like text before `svn:keywords` was set, is read from the repository at its revision. The operation lock is also an operating-system lock on `<mirror>/lock`, released if UAM ends, so two UAM instances never interleave; a revision-map line always starts on a new line after a torn one, and an unreadable state file is rebuilt from the map. A path with `svn:externals` is reported, since the mirror does not follow externals.

**Names Git keeps for itself.** SVN can hold a `.git` folder or file, for example when someone commits a library together with its own Git repository. Git refuses that name at every depth, in any case, and in its Windows forms (`git~1`, `.git.`, `.git:`), so the mirror leaves those paths out and goes on with the rest of the revision; they stay in SVN, and publishing next to them does not touch them. The warning names each path (repository-relative, down to the refused name) with the revision the mirror first met it in, and says plainly that UAM cannot tell which system that folder should follow when both Git's and SVN's own files are there, so it keeps following SVN. A Pull warns once per path; a new chat is told everything its workspace's path leaves out. A path met by a Pull that then fails, or by a publish, is named by the next Pull that succeeds. A symbolic link named `.gitmodules` is left out in the same way, because Git refuses that name for links; an ordinary file of that name is not. The state file keeps the list until SVN no longer has the path, and the chat's mirror state carries it (`leftOut`). A mirror an earlier version left stuck on such a path goes on with its next Pull.

**A path that was deleted and made again**, as SVN people start a branch over, stays the same mirrored path. Its next Pull imports the revision that made it again (the copy) as one commit that turns the old files into the new ones, then goes on with the revisions after it. Commits made on the deleted branch that had not been pulled yet, and revisions of the folder it was copied from, are not listed one by one: they are folded into that commit, whose files are exactly SVN's. The same holds for a path renamed away and back. An earlier version compared such a path with the history of what it was copied from, so a mirror could keep files SVN no longer had. The first Pull, Publish or new chat checks for that once per path and adds one correcting commit where the files differ; Pull reports it as that revision. A new chat still starts while SVN cannot be reached; the check then waits for the next action that reaches it.

## Publish

### Before anything is written

Publish refuses the whole branch, writing nothing to SVN, when:

- the upstream ref does not match the revision map (see [layout](#layout));
- the branch does not contain the latest pulled revision (rebase first);
- a commit is a merge, changes no files (SVN cannot record an empty commit), adds a Git submodule, writes inside a `.svn` folder, or has a file name with a control character, which Git allows and SVN cannot store;
- a commit is already published (its id is in the revision map);
- a commit adds a path Git's copy of the ignore rules matches (for files forced in with `git add -f`);
- a commit writes content SVN would rewrite as it stores it: an expanded keyword (`$Id: … $`) in an `svn:keywords` file, or line endings that differ from the file's `svn:eol-style`. Otherwise SVN would store different content from the agent's commit, and the mirror could not tell that from someone else's change;
- SVN has a newer revision on the path than the last one pulled.

Every message the person sees is worded by UAM: one plain line naming the commit by its subject, never SVN's raw output, error codes or the repository's address, and shown through the notification system. For example: "SVN has newer changes on trunk; pull them and rebase before publishing." SVN's own output goes only to the diagnostic log. Any failure the checks did not foresee is handled the same way: the bridge is reset, the journal cleared, and the person told that publishing the commit failed and that the diagnostic log has the reason.

### Replaying one commit

For each commit, oldest first:

1. Write the journal entry (commit, parent, the bridge's revision).
2. Move the bridge from the parent's tree to the commit's tree with a two-tree `git read-tree -m -u`, then schedule the SVN side from `git diff-tree --no-renames`: new folders and files are checked against SVN's ignore rules and added, deleted files are `svn rm`ed, executable-bit changes become `svn:executable` changes, and a versioned folder the commit emptied is deleted (Git cannot show an empty folder, so the agent saw it go). Every path reaches `svn` after `--` and with a trailing `@`, or one per line in a `--targets` file, so a name like `icon@2x.png` is not read as a peg revision, a name like `-dash.txt` is not read as an option, and a long list stays under Windows' command-line limit.
3. Start `svn commit` with the Git commit's full message and the revision property `uam:git-commit=<commit id>`. The message is given as the mirror's own `publish-message.txt`, which is how a `svn commit` that outlives UAM is recognised. Setting a revision property during a commit needs no server hook.
4. Check that no one else's revision of the path landed between the bridge's revision and the new one. If one did, stop: keep the journal entry, marked as waiting for a Pull with the new revision, and ask the person to pull. Otherwise record the new revision: if its tree equals the commit's tree and its parent is the previous upstream commit, the upstream ref fast-forwards to the agent's own commit, so the branch and the mirror share commit ids and the next publish has nothing to rebase.
5. Remove the journal entry. (A Pull removes an entry waiting for it, once it has mapped that revision.)

Renames publish as a delete and an add; using `svn move` for an exact Git rename is a later improvement. A change between a file and a symbolic link is refused in the first version.

Git never shows an SVN folder that holds no files, so a commit can add a file or a link under such a folder's name. UAM looks for the folder just before it writes that commit into the bridge and refuses with the folder's name, because the link would otherwise cover the folder, and SVN's own clean-up would then reach through the link into whatever it points to. The check runs per commit rather than for the whole list beforehand, so replacing a folder in two commits (remove it, then add the link) still publishes. A file name that is not valid UTF-8 is refused before anything is written, because SVN cannot store it.

Cleaning the bridge never follows a link. UAM first removes every link in it, the link itself and nothing behind it, whatever `svn status` says about the folder it covers, and only then runs `svn`, which restores the links SVN has and removes unversioned files. A bridge SVN still cannot clean is replaced by a fresh checkout at the same revision, once the SVN server has answered, so a mirror that such a publish left stuck recovers on the next Pull or Publish.

### When it goes wrong

| Situation | What SVN does | What the mirror does | What is kept |
|---|---|---|---|
| Someone changed the same file after the last pull | Refuses the commit (out of date); SVN commits are atomic, so nothing is written | Resets the bridge to the parent, stops, and says to pull, rebase and publish again | Earlier commits stay published; this and later commits stay on the branch unchanged |
| Someone changed a different file after the last pull | **Accepts** the commit: SVN only checks out-of-date per file, so the new revision combines both changes | Step 4 finds the other revision, imports nothing and stops, asking the person to pull; Publish refuses until they do. The Pull imports the other revision and then this one as a new commit (its tree differs from the agent's) and records which commit it came from | The branch is unchanged; after a rebase onto the upstream ref, Git drops the published commit (same patch) and the rest can be published |
| SVN stores the commit with different content and nobody else committed | Accepts it | The same import, but with no other revision in between UAM says SVN stored the commit differently and asks for a rebase and a check, rather than blaming a newer change. The checks before publishing make this rare | As above |
| A commit adds a file or link where SVN has a folder without files | Would refuse the commit | Refuses before the commit touches the bridge, naming the folder | Nothing is written to SVN, and nothing a link points to is touched |
| The bridge cannot be cleaned, for example because it holds a file name SVN cannot read | Nothing | Replaces the bridge with a fresh checkout at the last mapped revision, and keeps the old one while SVN cannot be reached | Everything |
| A new file is ignored by SVN | Would add it silently | Refuses before the commit and resets the bridge | Nothing is written to SVN |
| An upstream ref moved outside UAM | Nothing | Refuses before anything is written | Everything |
| UAM stops after `svn commit` and before recording it | The revision exists with `uam:git-commit` set | The next Pull or Publish finds a publish in progress in the journal. While a process with the mirror's publish message file on its command line is still running (macOS and Linux; Windows has no such check), UAM leaves the bridge alone and says that an earlier publish is still running; once it has gone, UAM removes every link from the bridge without following one, runs `svn cleanup` (a checkout an interrupted `svn` left behind refuses `revert` until cleaned), reverts the bridge and returns it to the journal's revision. It then looks for the commit's own revision by its `uam:git-commit` property, also in the path's history from before a rename away and back. If someone else's revision of the path came before it, or the path was renamed since, UAM imports nothing and marks the journal as waiting for a Pull, as in step 4; otherwise it records the mirror up to that revision only. The revision is mapped to the commit now, or by that Pull, and never published twice | Everything |
| UAM stops after step 4 recorded the revision but before the journal was cleared | The revision exists | The same recovery: recording finds nothing new, so UAM then brings the bridge up to the revision the mirror has recorded, rather than leaving it behind the ref | Everything |
| UAM stops before `svn commit`, or the commit never completed | Nothing | The same recovery finds no property; the commit is still unpublished on the branch | Everything |
| The chat is stopped, or its session ends, while an agent’s publish runs | A commit it is already writing completes | Stops before the next commit, never inside `svn commit` or before that revision is recorded. A commit still being prepared is undone and its journal entry cleared. The outcome lists the revisions written so far; if that was every commit, the publish simply succeeded | Published commits stay in SVN and in the mirror; the rest stay on the branch unchanged |
| UAM stops during a publish to a path that is then deleted in SVN | The revision exists, or nothing | The next action resets the bridge and clears the journal: nothing of that path is left to bring in, and the other paths go on | Everything |
| UAM or Git is killed while Git holds a lock file in the mirror | Nothing | The next operation removes the lock file, once no running process names the mirror, and continues. A lock that Pull's own fetch left on an `svn/*` ref of the chat's repository is removed by the next Pull once it is a minute old; the chat's other locks are never touched | Everything |
| UAM stops during a pull | Nothing | The next operation repairs the ref from the revision map (see [layout](#layout)) and continues; no revision is imported twice | Everything |
| UAM stops after creating a new SVN branch and before mirroring it | The branch exists, with `uam:git-branch` set on its copy revision | Not handled by the spike: a retry fails because the branch exists. The product version should find the copy by that property and attach it | The Git branch and its commits |
| Something the checks did not foresee fails | Nothing is committed | Resets the bridge, clears the journal and gives one worded line; the raw output goes to the log | Everything |
| Authentication or network failure | Refuses the commit | Resets the bridge and says SVN refused the commit and that the diagnostic log has the reason | Everything |

No failure rewrites a chat branch, discards a commit or touches the person's checkout. The only ways a published revision can differ from its Git commit are the two "accepts" cases, and the mirror then imports what SVN really holds rather than claiming the agent's tree.

A server whose `start-commit` or `pre-commit` hook refuses unknown revision properties would refuse every publish. Then, as David decided, UAM publishes without the property and adds one line, `UAM-Git-Commit: <commit id>`, to the end of the SVN log message instead, and recovery and Pull look for that line. It is the only change UAM makes to a message. The spike does not exercise this fallback, and which servers refuse the property needs checking against real ones.

## Publishing a new branch

A Git branch with no SVN path yet is published by a server-side `svn copy` to the configured branches location, followed by the branch's commits on the new path. The branches location comes from **SVN repository layouts** in Settings, as [#520](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/520) defines it. Following the [#520 decision](../documentation-review.md#svn-branch-creation), which David confirmed applies in this mode too, UAM asks each time whether to copy from the working copy's revision (the default) or from trunk HEAD, and writes an editable default message. The copy needs the person's approval like every other change to SVN.

**Interim reading, for David to confirm:** a chat's working copy in this mode is its Git worktree, so the default copies the SVN path at the revision the Git branch starts from (the revision mapped to the point where the branch left the upstream ref), the content the branch's commits were made on. It can be newer than the revision of the person's own checkout, as in the spike (`/trunk@18` while the checkout was at r2). The copy revision then maps to that same Git commit, because a copy changes no content, and the commits replay without a rebase. Choosing trunk HEAD instead copies newer content, so the branch must first be rebased onto the pulled revisions.

## Spike results

`python3 tools/svn-git-mirror-spike/spike.py`, run on 2026-11-23 on Linux with SVN 1.14.3 and Git 2.43.0, against a disposable `file://` repository with the standard layout, `svn:ignore` (including on a folder named `lib[1]`), `svn:global-ignores`, a versioned file matching an ignore pattern, an executable script and an `svn:keywords` file. A second SVN user (`bob`) made the concurrent commits. All 25 checks passed:

| # | Check | Result |
|---|---|---|
| S1 | The mirror's first commit equals the checkout's revision: versioned `*.o` kept, ignored junk in the person's checkout left out, `$Id$` unexpanded | Pass |
| S2 | Translated Git excludes agree with `svn status --no-ignore` on 20 probe paths (15 ignored by both), including two inside `lib[1]` | Pass |
| S2b | A file inside a new unversioned folder: Git ignores it, while SVN reports only the folder | Pass (the reason publish adds folders before checking files) |
| S3 | Three commits published as consecutive revisions r3–r5, in order, with identical messages; they include `icon@2x.png` and `-dash.txt` | Pass |
| S3b | Each revision's exported tree equals its Git commit's tree | Pass |
| S3c | `svn:executable` set and removed from the Git mode; the folder Git emptied is deleted | Pass |
| S3d | The upstream ref fast-forwards to the agent's own commit ids | Pass |
| S4 | A file forced in with `git add -f` that SVN ignores is refused before any revision | Pass |
| S4b | With Git's excludes removed, SVN's own check still refuses it, and the bridge is clean | Pass |
| S5 | A same-file change between the check and the commit: SVN refuses it as out of date, the earlier commit stays published, the branch and the bridge are intact | Pass |
| S5b | Pull, rebase with a real Git conflict in the chat worktree, resolve, publish: both changes are in SVN | Pass |
| S6 | A different-file change between the check and the commit: SVN accepts; Publish stops without importing the other person's revision and refuses until a Pull, and the Pull then imports both and clears the journal | Pass |
| S6b | After a rebase, Git drops the published commit and the remaining one publishes | Pass |
| S7 | A simulated stop right after `svn commit`: recovery maps the revision from `uam:git-commit`, and publishing again writes nothing | Pass |
| S7b | A simulated stop after the publish recorded its revision but before the journal was cleared: recovery leaves the bridge at r16, the recorded revision, and the next commit publishes as r17 | Pass |
| S7d | At the next start the interrupted publish's `svn` is still running: a Pull says so and changes nothing; once it has ended, the next Pull settles the publish and maps the revision to the agent's commit | Pass |
| S7c | Someone else's revision lands before a commit and UAM stops right after the commit: recovery imports nothing, marks the journal as waiting for a Pull, Publish refuses with "pull trunk", and the Pull imports both and clears the journal | Pass |
| S8 | A pull while a chat worktree has uncommitted and untracked files imports r18: only the upstream ref moves; the worktree, the chat branch and the person's checkout (still at r2 with its edit) are unchanged | Pass |
| S9 | A new Git branch published with `svn copy` to `branches/chat branchy 1.0` from `/trunk@18`, the revision the branch starts from (the person's checkout is at r2), then its commit; the encoded ref name is valid | Pass |
| S10 | Pull of 30 small revisions | Pass, 1.9 s (about 62 ms per revision) |
| S11 | A simulated stop between the revision-map line and the ref move: the next pull repairs the ref and imports nothing twice | Pass |
| S12 | An upstream ref moved by hand from a chat worktree: publish refuses and SVN is unchanged | Pass |
| S12b | With the ref restored, the same commit publishes | Pass |
| S13 | A commit with an expanded `$Id: … $` is refused before publishing | Pass |
| S14 | A file name with a tab is refused before publishing, in words, leaving the bridge clean and no journal | Pass |

Findings the design now relies on: an explicit `svn add` adds ignored files; SVN refuses an out-of-date commit only per file, so the different-file race must be detected after the commit; staging from the working files would put expanded keywords into Git; `@` and leading `-` in file names need `--`, a trailing `@` or `--targets`; and `svn propget --xml` names targets by absolute path.

**Not covered by the spike:** Windows and macOS (line endings under `svn:eol-style native` both at import and publish, `core.ignoreCase`, symbolic links, process-id checks), real servers over HTTP or `svn://` (authentication, hooks, revision-property policy), SSH workspaces, externals, sparse checkouts, auto-props that set `svn:keywords` or `svn:eol-style` on new files, large trees, locks (`svn:needs-lock`), renames, a stop during `svn cleanup` itself, and concurrent use by two UAM instances.

## Placement in UAM

Following the [VCS boundaries](../architecture/vcs-boundaries.md), the product version is a mirror service in `src/app` beside `SvnBranchService`, with SVN and Git commands run through injected argv-only runners so the same fake-runner tests apply. It depends on the remaining [#519](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/519) work (worktree, isolation and branch methods behind the VCS interface) and on [#520](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/520) SVN branch creation. Real-SVN tests follow `tests/svn_branch_integration.py`: registered only where `svn` and `svnadmin` exist, against `file://` repositories.

## Proposed slices

1. Mirror creation, pull and the ignore mapping, local workspaces only, with chats using mirror worktrees; no publish. Tests: S1, S2, S8, S11, S12 and incremental staging.
2. Publish to the existing path, with the journal and recovery. Tests: S3 to S7d, S13 and S14.
3. Branch publish through #520's branch creation. Test: S9.
4. SSH workspaces, renames with `svn move`, and Windows and macOS line-ending and case checks.

Each slice needs its own UI for the two actions, their approvals and their errors, which needs Claude review and David's approval under [AGENTS.md](../../AGENTS.md). Slice 2 also needs the approval rule above in UAM's approval handling below YOLO; the hidden setting that turns the rule off is part of it.

## Decisions

David answered this note's questions on 2026-11-23; each answer is applied in the sections above and [recorded in the documentation review](../documentation-review.md#svn-through-git).

| Question | Answer |
|---|---|
| Carry the person's uncommitted SVN edits into new chats? | No: new chats start from the clean committed revision |
| Import other people's revisions during Publish? | No: Publish stops and asks; Pull first, then Publish |
| May agents pull and publish? | They may request either; each request needs the person's approval |
| Delete an SVN folder that a published commit emptied? | Yes |
| Which revision does a new branch copy from? | As #520: ask each time, defaulting to the working copy's revision (which revision that is in this mode is an [interim reading](#publishing-a-new-branch)) |
| How do several workspaces of one repository share a mirror? | Keyed by repository root URL and UUID, shared by workspaces at their own revisions |
| A server refuses custom revision properties? | Fall back to a one-line `UAM-Git-Commit` trailer in the log message |
| Approval for changes outside the computer | Every SVN commit and copy to a URL needs explicit approval by default in modes below YOLO, following the [2026-12-01 decision](../documentation-review.md#yolo-has-no-checks). Decided 2026-12-15: the person's own Publish or branch creation, from a control showing the SVN path and the commits (or the copy and its message), is the approval; an agent's Publish asks once on one card listing every commit (subject and files) with the SVN path, publishes exactly that list onto that path, and asks again when the list or path changes ([approval](#approval-for-changes-to-svn)) |
