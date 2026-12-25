# Design note: merging SVN branches in the commit panel

**Status:** design for [issue #520](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/520), **approved by David on 2026-12-13** with the [decisions below](#decisions). Approval of the design is not acceptance of an implementation. Slices 1 and 2 are implemented in `svn_history.cpp` (`svn_history::Merge`) behind the commit panel's Merge; not built from this note: Stop during Preview, listing the eligible revisions on request (the dialog shows their count), a merge in a local snapshot chat (refused, like Git's), and the real-svn merge cases in the Linux SVN branch service job (they run in `uam_core_tests` on every platform with svn). David decided on 2026-12-12 (D13) that in-app branch merge is in V5.3.0 and that SVN merge is built only after he approves this note. Git merge comes first: a confirmed `git merge --no-ff` of a local branch from the commit panel that stops on conflicts with **Abort merge** and never pushes. This note keeps the same entry point and shape for SVN, and changes only what SVN needs to work differently.

## What the person sees

The commit panel's branch row gets **Merge** for an SVN working copy too, behind a new `Merge` capability that SVN would then declare. The confirmation names the working copy's path (`branches/feature-x`) and offers one source to merge from:

- **Catch up from the origin (sync merge).** For a branch or tag copy, the default source is the path it was copied from, which History's graph already finds (the copy point, found back through renames). The dialog shows how many origin revisions merge tracking still has to merge, from the same `svn mergeinfo --show-revs eligible` read that fills the graph's origin rail, and lists them on request.
- **Bring a branch back (reintegrate merge).** For a main line, the sources are the branches copied from it, listed from the repository layout's branches folder the way the composer's branch picker lists them. Only branches whose copy point is this path are offered. When merge tracking says the branch still has origin revisions it has not merged, the dialog says to catch the branch up first and offers nothing to confirm.

Before anything is written, **Preview** runs `svn merge --dry-run` and lists the paths the merge would add, change, delete or conflict, capped like the changed-files list. Merge runs the real merge only after the person confirms. It changes the working copy only: nothing reaches the repository until the person commits.

After a clean merge the panel lists the merged changes, including the property change on the working copy's root that records `svn:mergeinfo`, and the notice says the merge must be committed to take effect. When files conflict, the merge stops with conflicts postponed and the panel's existing Conflict rows and **Resolve** menu take over (`working`, `theirs-full`, `mine-full`, and Mark resolved only for tree conflicts). **Abort merge** puts the working copy back as it was before the merge.

## Commands

| Step | Command (run through the chat's `VcsCommandRunner`, locally or on its SSH host) |
|---|---|
| Find the target and its origin | `svn info --xml`, then the existing origin lookup in `svn_history.cpp` |
| Eligible revisions | `svn mergeinfo --show-revs eligible --recursive -- ^/<source>@HEAD <target>` (already used for the graph); recursive, because a folder or file with its own merge record can lack a revision the root has, and SVN then refuses to reintegrate |
| Preview | `svn merge --dry-run --non-interactive --accept postpone -- ^/<source>@<rev> .` |
| Merge | `svn merge --non-interactive --accept postpone -- ^/<source>@<rev> .` |
| Conflicts | `svn status --xml` for conflicted items; resolving is the existing `svn resolve --accept …` action |
| Abort | `svn revert --depth infinity .`, which also removes the files the merge added. Files the person copied with svn since the merge are first taken out of version control with `svn delete --keep-local`, because a revert would delete them. Everything the merge deleted or replaced (`svn diff --summarize .`, which also names what was inside a folder) is first compared with what is on disk (`svn diff --summarize --old <folder>`), because `svn status` does not show a file the person put in its place; if there is one, nothing is reverted |

Names are followed both ways through renames: back to the copy that started a line, and forward to what an origin is called now, by finding the revision that removed its old name. A folder below the branches folder is a branch root when it is itself a copy; otherwise it only groups branches, which are looked for in it, three folders deep and 100 entries in all, direct ones first.

Both cases use the automatic merge of SVN 1.8 and newer: `svn merge ^/<source>` with no revision range. SVN works out whether it is a sync or a reintegrate merge from merge tracking, so UAM never passes the deprecated `--reintegrate` or a hand-made range. `<rev>` is the repository revision read just before Preview, pinned so Preview and Merge merge the same revisions; when the source has moved since, Merge says so and asks for a new Preview instead of merging something the person did not see. Sources are repository paths with SVN's own `^/` prefix, never URLs to another repository; a path the layout does not place under this repository is refused, as the composer's selector refuses it today. `--accept postpone` keeps svn from prompting; when svn merges in steps and one ends in conflicts it exits with only E155015, having recorded that step, which UAM reports as a merge with conflicts and later revisions left; `--non-interactive` makes a prompt for credentials fail with the existing plain line about `svn info <url>`.

## When the working copy can merge

UAM refuses Merge with one plain line, before running anything, when:

- the chat's agent or terminal is working, another chat sharing the working copy is working or busy, or a chat in a local snapshot of it is porting back (the same fence as Update and Resolve, held until the merge or its abort finishes);
- the working copy has local changes, conflicts or a lock left by an interrupted command (`svn status` shows anything other than unversioned files and unchanged externals, or `svnversion` reports `M`);
- its own branch has newer commits than the working copy, because SVN would refuse the merge's commit; the panel advises **Update** first;
- an unversioned, ignored or external item is where the merge would put a file. SVN leaves such a file out, exits successfully and records it as merged. The dry run runs again just before the real merge, and if the real merge still leaves something out the panel says so and does not offer to commit it;
- its items are at mixed revisions (`svnversion` shows a range such as `3:5`) or part of it is switched (`S`). SVN refuses a reintegrate merge in that state and a sync merge into it records misleading merge tracking, so the panel offers **Update** first, and Merge is enabled after the working copy is at one revision;
- the workspace is a subfolder of the checkout, the target is a tag (a path under the layout's tags folder), or the working copy is sparse (`--depth` below infinity). Merge tracking is recorded on the folder merged into, so a merge into part of a branch splits its history;
- the server's merge tracking cannot be read. UAM does not merge without it, because a later merge could then apply the same revisions twice.

A Git snapshot of an SVN working copy merges into the working copy it came from, as Update does, and the snapshot chats keep working in their own copies.

## Committing the merge

The commit stays separate and explicit. A merge in SVN is not finished until it is committed, and an SVN commit is a commit to the server, so it follows the [rule that remote commits always ask](../documentation-review.md#remote-commits-always-ask):

- When the person commits from the panel, the panel's confirmation is the approval. While a merge is uncommitted, the panel replaces its file-by-file selection with **Commit merge**, which commits the whole working copy, because a merge committed without its root `svn:mergeinfo` change or without some of its files breaks merge tracking. The default message is `Merge ^/trunk r101:r120 into branches/feature-x` (or `Reintegrate ^/branches/feature-x into trunk`), which the person can edit.
- When an agent asks to commit a merge, through `svn commit` or a UAM tool, the request waits for the person on the same remote-commit approval card agents get today, with the message and the number of files shown.

**Update** stays refused while a merge is uncommitted, except when the branch has newer commits: SVN refuses the merge's commit until they are in the working copy, so exactly that update runs and the merge can then be committed. If the newer commits already contain the same merge (`svn mergeinfo --show-revs eligible` has nothing left of it for the branch), the update is refused too: it would remove the merge state and leave conflicts with the merge's own files, so the panel advises to abort and then update.

After a reintegrate merge is committed, the panel says the branch can be deleted or kept for reference; UAM does not delete it.

## Remote hosts

On an SSH workspace, every command runs on the host through the runner, as History, Update and Resolve do now, with the host's own `svn` and its own credentials. Merge holds the runner's queued-work lease like Update. A merge cannot be stopped once svn has started writing, because stopping it would leave the working copy locked and half-merged; **Stop** is offered only during Preview. If the connection drops during the merge, the panel says the outcome is unknown and asks for a refresh, which shows either the merged changes or a locked working copy that needs `svn cleanup`.

## Logging

Each Preview, Merge and Abort writes one diagnostics line with its outcome and counts (revisions merged, files changed, conflicts), never source or target paths, file names or messages, matching the [logging rules](../engineering/logging.md).

## Tests

Real-svn cases against disposable `file://` repositories, skipped without `svn` and `svnadmin` and required under `UAM_REQUIRE_SVN=1`, in both `uam_core_tests` and the Linux SVN branch service job:

- `SvnMergeFromTrunkRecordsMergeinfo`: a branch behind trunk merges it, the branch's root gains an `svn:mergeinfo` entry for the merged revisions, and eligible revisions are then empty.
- `SvnMergeConflictPostponed`: the same line changed on both sides leaves a conflict that Resolve can settle; nothing was committed.
- `SvnReintegrateMergeIntoTrunk`: a fully synced branch merges back into a trunk working copy; a branch that is still behind is refused.
- `SvnMergeRefusesMixedRevisionsAndLocalChanges`, `SvnMergeAbortRestoresWorkingCopy` and `SvnMergeRefusesTagsAndSubfolders`.
- `SvnMergeAbortKeepsFilesThePersonMade`, `SvnMergeAbortKeepsAFileBroughtBackFromTheSource`, `SvnMergeAbortKeepsFilesInAFolderTheMergeReplaced` and `SvnMergeAbortRefusesToReplaceFilesThePersonMade`: an abort never costs the person a file. `SvnMergeAbortRemovesFilesOlderThanTheMergedRevisions`: nor does it leave the merge's files behind as theirs. `SvnMergeAbortChecksManyDeletedFilesAtOnce`: that check does not run svn once per file.
- `SvnMergeRefusesWhatSvnWouldLeaveOut`, `SvnMergeReportsWhatSvnLeftOutAfterAll` and `SvnMergeIsRefusedWhereAnExternalIsInItsWay`: nothing is recorded as merged that was left out unnoticed.
- `SvnMergeNeedsItsOwnBranchUpToDate`, `SvnMergeAlreadyCommittedElsewhereIsAbortedNotUpdated`, `SvnMergeWithAConflictOnTheRootFolderIsStillAMerge` and `SvnMergeDoesNotCountExternalsAsLocalChanges`.
- `SvnMergeStoppedHalfwayByConflictsIsFinishedByMergingAgain`, `SvnMergeAcceptsBranchesGroupedInAFolder`, `SvnMergeFollowsRenamedBranchesAndMainLines` and `SvnReintegrateWaitsForFoldersWithTheirOwnMergeRecord`.
- A remote case through the fake-SSH runner fixture already used for SVN commits, plus Vitest cases for the source choice, Preview, the merge-commit form and the remote-commit card.

Windows coverage follows the existing real-svn cases. David's live check on his work server covers a real sync merge, a conflict and a merge commit.

## Proposed slices

1. Sync merge from the origin: Preview, Merge, conflicts through Resolve, Abort, Commit merge. Local and SSH workspaces.
2. Reintegrate merge into a main line, with the branch list.
3. Later, if wanted: cherry-picking single eligible revisions from the graph, and drawing recorded merges in the graph. Neither is part of this note.

## Decisions

**Approved by David, 2026-12-13**, answering this note's open questions:

1. **Sources:** sync from the origin and reintegrate back into it only; merging an arbitrary branch or path is not offered.
2. **Preview:** required before Merge; Merge stays disabled until a Preview of the same source and pinned revision has run.
3. **Abort:** reverts the working copy and deletes only the files the merge added; nothing else unversioned is touched. SVN's own revert removes exactly those files, so UAM deletes nothing itself.
4. **Committing:** **Commit merge** commits the whole working copy.
5. **Mixed revisions:** the panel offers Update first and refuses Merge until the working copy is at one revision; Merge never updates by itself.
6. **Subfolders:** a workspace that is a subfolder of the checkout is refused.
7. **Agent use:** merging is a person-only action in the panel. Agents only request the commit of a merge, which waits on the remote-commit approval card.
