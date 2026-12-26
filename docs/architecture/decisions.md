# Recorded product decisions

This page records decisions already agreed with David. It also states whether the current code implements them.

## One notification system

**Agreed 2026-10-12:** app-wide messages should use the notifications panel and one shared transient alert surface. Replace feature-specific popups, including the collection-move failure toast and bottom-right upgrade notice. Features must not add their own popup systems.

**Implementation:** Implemented. Verification, Claude review and user testing remain pending (`Single Notification System` in the [archived V5 change log](https://github.com/davidtaylor6130/Universal-Agent-Manager/blob/1d4865fcb/V5%20Improvement%20Change%20log.md)); [Notifications](../ui/notifications.md) owns the delivered behaviour.

## Remove organization undo

**Agreed 2026-10-12:** remove the organization undo feature, including its toast, store and backend undo payloads for workspace, collection, reference and resource reorder/move operations. Route failures through notifications.

**Implementation:** Implemented. The organization undo toast, store and payloads are removed; verification, code review and user testing remain pending (`Remove Organization Undo` in the [archived V5 change log](https://github.com/davidtaylor6130/Universal-Agent-Manager/blob/1d4865fcb/V5%20Improvement%20Change%20log.md)).

Do not mark either decision complete from documentation alone; completion requires the tracked review and user-test gates to clear.

## Remove the browser companion

**Agreed 2026-12-17:** David decided to “scrap the web app entirely”. The browser phone companion (the React phone shell at `/companion`, its browser transport, web manifest and service worker) is removed; the [native iPhone client](../phone-native.md) is UAM's phone interface. The companion server, pairing, tokens, HTTPS proxy and [protocol](../reference/companion-protocol.md) stay for the native client, and the pairing address keeps its `/companion` path, which the native client accepts. The server serves no files: every GET outside the automation API and its webhook route returns 404.

**Implementation:** Implemented. Review and David's acceptance remain pending.

## Existing VCS panel

**Decision, 2026-10-25:** David keeps the existing Git/SVN commit panel in V5 and asked for it to be fixed rather than removed (answer relayed through the V5 coordinator for the SVN support task). This resolves the 2026-10-16 discrepancy in which older release instructions excluded dedicated VCS panels. It keeps the existing panel only; new panel features such as branch, tag, revert, lock or changelist controls still need their own approval.

**Decision, 2026-11-11:** David asked for SVN to be a first-class option in the GUI: a log and history view with changed paths and per-revision diffs, plus status, diff, update, commit, revert, blame and branch or tag switching where they make sense. The first slice adds [history and update](../changes/commits.md#history-and-update) to the existing panel. After trying a mock the same day he asked for three additions in that slice: clearer separation of the panel's views, a per-repository setting for which folders hold trunk, branches and tags, and a comparison of a branch with its origin. After a second look he kept the branch graph and its one-line copy point with a List or Graph switch, and removed the rest from this slice: view headings other than Commit, ahead and behind counts and the diff against the origin. Queued as separate later slices: merging from the origin with a dry run (which brings back ahead, behind and the diff against it), revert and resolve, a branch or tag switcher with create, and blame with file history. Drawing merges in the graph and the Git-over-SVN mode also remain unbuilt; locks and changelists were not requested and still need approval. The Release Slice in `AGENTS.md` now names the kept commit panel and this V5.1 SVN work as the in-scope exceptions. Review and David's acceptance of the first slice are pending.

**Change, 2026-11-23:** the SVN update and conflict fix requested that day brings resolve forward from the queued "revert and resolve" slice: each conflicted path in the panel can be marked resolved with svn's whole-file choices (keep the file as it is, the repository's version or the local version), after confirmation. Revert, and resolving a conflict line by line, remain later work. **Decision, 2026-11-23:** David approved this scope change, so the Release Slice in `AGENTS.md` names history, update and conflict resolution as the V5.1 SVN work in the panel. That approves the scope, not the implementation: review and David's acceptance of it are pending.

**Decision D12 (#519):** the panel's "open in" actions are limited to opening the repository's web page in the browser (an http or https address from the Git remote or SVN URL) and revealing the workspace folder in the file manager. No IDE or terminal launchers. See [Open in](../changes/commits.md#open-in).

**Decisions, 2026-11-23:** David decided how SVN branches are created ([#520](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/520)) and that the Git-over-SVN mode uses a Git mirror UAM owns, with pulls always explicit and one-way ([#521](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/521)). Both are recorded in the [documentation review](../documentation-review.md#svn-through-git); the mode's first slice is a [design note](../reference/svn-git-mirror-design.md), and neither decision approves its UI. The same day he decided that external version-control adapters ([#522](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/522)) may only offer buttons that open URLs or files, each adapter approved once in Settings ([documentation review](../documentation-review.md#extension-adapters)); this does not approve adapter buttons in the commit panel either. He also ruled that every action committing outside the person's computer (SVN commit or copy to a URL, `git push`, remote branch or tag creation, pull-request merge) needed explicit approval by default even in YOLO. On 2026-12-01 David limited that default to modes below YOLO ([remote commits](../providers/permissions/permissions.md#remote-commits)).

**Decision, 2026-12-26:** David put the read-only version-control adapters in the commit panel ([#522](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/522), [#1271](https://github.com/davidtaylor6130/Universal-Agent-Manager/pull/1271)) into V5.3.1: "Add #1271 to V5.3.1". They stay behind their opt-in [build flag](../build-flags.md), off by default. The Release Slice in `AGENTS.md` names them as an in-scope exception. That approves the scope; his acceptance of the finished screens is pending.
