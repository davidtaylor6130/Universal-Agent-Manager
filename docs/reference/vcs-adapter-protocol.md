# VCS adapter protocol, version 1

**Status:** specification, conformance runner and sample for the first slice of [issue #522](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/522). In builds with the opt-in `UAM_ENABLE_VCS_ADAPTERS` flag, Settings registers and approves adapters ([Version control](../settings/version-control/version-control.md#adapters)) and the commit panel offers them as read-only systems for local workspaces ([External systems](../changes/commits.md#external-systems)); UAM starts an adapter only when the person chooses it there. [In UAM](#in-uam-version-1) lists what is and is not implemented; nothing is accepted. [David's decisions of 2026-11-23](../documentation-review.md#extension-adapters) set two rules this page builds on: an action button may only open a URL or a file, and each adapter executable is registered and approved once by the person in Settings. His answers of the same day to this page's questions are [recorded below](#decisions).

An adapter lets someone add a version-control system to UAM without changing UAM. It is a separate program that UAM starts and talks to over standard input and output, in the same JSON-RPC style as ACP, so a crashing or misbehaving adapter can never take UAM down with it (no plugins load into UAM's process, as decided on 2026-10-25). Version 1 is read-only: an adapter can report status, diffs, history and branches, and offer buttons that open a web page or show a file. Writing operations come in a later version.

| File | Purpose |
|---|---|
| [`tools/vcs-adapter/conformance.py`](../../tools/vcs-adapter/conformance.py) | The conformance runner authors run against their adapter |
| [`tools/vcs-adapter/sample_folder_adapter.py`](../../tools/vcs-adapter/sample_folder_adapter.py) | A sample read-only adapter for a plain folder; it passes every check |
| [`tools/vcs-adapter/selftest.py`](../../tools/vcs-adapter/selftest.py) | Proves the runner passes the sample and catches each [deliberate fault](../../tools/vcs-adapter/fixtures/misbehaving_adapter.py); CTest `uam_vcs_adapter_conformance` |

## Registration and trust

The person registers an adapter in Settings with its executable, its arguments and a name. UAM never takes an adapter command from a repository, a chat or an agent, and refuses an executable or script that lies inside a registered workspace, because a repository's content is not trusted. Before the first launch, UAM shows the exact command line and asks for approval. As David decided, the approval covers the adapter's executable and its own install folder: the command line, a SHA-256 hash of the executable, and hashes of every file in the folder that holds the adapter (for an interpreter command such as `python3 /opt/folder-adapter/adapter.py`, the interpreter and the script's folder `/opt/folder-adapter`, including the modules the script loads from it). Any change to either, an added, removed or edited file included, makes UAM ask again before the next launch. What the adapter loads from outside that folder, such as an interpreter's installed packages or a `PYTHONPATH`, is not covered. An adapter must therefore not write into its own folder either, such as a log, a cache or a runtime's bytecode. It lives in a folder of its own, and UAM refuses one that lies inside a registered workspace, in Settings and again before each launch. Refusing folders shared with other programs, such as a system `bin` folder or the home folder, is a design detail of the Settings slice: a fixed list of system and home folders is the starting point, and how to recognise other shared folders is not settled.

## Launch and transport

- **Where.** Local only in version 1: UAM starts adapters on the person's computer for local workspaces. Starting them on an SSH host through the helper comes later.
- **Process.** One adapter process per workspace that uses it, started on first use in an empty folder UAM owns, not in the workspace: a program the adapter runs by bare name must not be found in the repository. The workspace path arrives in `initialize`. The adapter runs in a Job Object that kills its members when closed on Windows, and in its own process group elsewhere, and stopping it stops everything it started. A process group does not hold a child that starts its own session (`setsid`), so on macOS and Linux UAM also reads, just before it stops the adapter, each descendant outside the adapter's group with its start time, and right after the group stop kills each one whose start time is unchanged, so a process number reused in between is never hit. A descendant that has already left both the group and the tree (its parent exited first) is not found.
- **Environment.** Only what a program needs to start: `PATH`, `HOME` or `USERPROFILE`, `LANG`, `LC_ALL`, `LC_CTYPE`, the temporary-folder variables, and on Windows `SYSTEMROOT`, `WINDIR`, `COMSPEC` and `PATHEXT`, plus `NoDefaultCurrentDirectoryInExePath=1` so Windows does not search the current folder for programs, and `PYTHONDONTWRITEBYTECODE=1` so Python does not write `__pycache__` into the approved folder. `PATH` holds the folders UAM's own launcher searches: on macOS an app opened from the Dock has only the system folders in its `PATH`, so UAM adds Homebrew's and the usual per-user program folders. No provider keys, tokens or proxy settings.
- **Framing.** JSON-RPC 2.0, one UTF-8 JSON object per line, ended by `\n`. No batches. Text holds only valid Unicode (no `\ud800`-style half of a pair) and numbers are finite, so no `NaN` or `Infinity`: UAM's parser refuses the message and stops the adapter. A file whose name is not valid Unicode, or not allowed by the [path rule](#methods), is left out and the list marked `truncated`; one such path makes UAM refuse the whole list. Standard output carries only protocol messages; anything else there is a protocol violation. Standard error is for the adapter's own diagnostics: UAM drains it, keeps the last 64 KiB for the diagnostic log and never shows it in a chat.
- **Direction.** UAM sends requests; the adapter only answers them, one at a time in version 1. An adapter must not send requests or notifications. A notification from UAM (a message without `id`) needs no answer; version 1 defines none.
- **Shutdown.** UAM sends `shutdown`, the adapter answers `null`, UAM closes standard input and the adapter exits with code 0 within 2 s. An adapter must also exit within 2 s when its standard input closes without `shutdown`.

## Limits

| Limit | Value | When it is broken |
|---|---|---|
| Time to answer `initialize` | 5 s | UAM stops the adapter |
| Time to answer any other request | 10 s (sent as `limits.requestTimeoutMs`) | UAM stops the adapter |
| One message | 4 MiB (sent as `limits.maxMessageBytes`) | UAM stops reading and stops the adapter. An adapter keeps every reply under the limit it was sent: a diff whose reply would be larger answers `tooLarge`, and a status list is cut and marked `truncated` |
| Standard error kept | Last 64 KiB | Older output is dropped; never an error |
| Changed files in one status | 10,000, then `truncated: true` | — |
| Nesting in one message | 64 levels | UAM stops the adapter: copying a deeper value would overflow UAM's stack |
| Error message | One line, at most 200 characters | UAM shortens it to one line |
| Actions | 8 per adapter | UAM refuses the adapter |

When UAM stops an adapter, it shows one plain line through the notification system, for example "The Folder adapter stopped responding.", and marks that workspace's version-control status unavailable. As David decided, it starts the adapter again only on the next request the person makes, never in a loop; after three stops within ten minutes it leaves the adapter off for that workspace until the person turns it back on in Settings.

## Handshake

The first request is always `initialize`:

```json
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{
  "protocolVersion":1,
  "client":{"name":"UAM","version":"5.2.0"},
  "workspace":{"path":"/absolute/workspace"},
  "limits":{"maxMessageBytes":4194304,"requestTimeoutMs":10000}}}
```

```json
{"jsonrpc":"2.0","id":1,"result":{
  "protocolVersion":1,
  "adapter":{"id":"folder-sample","name":"Folder (sample)","version":"1.0.0"},
  "capabilities":["status","diff"],
  "actions":[
    {"id":"show-folder","label":"Show folder","kind":"openFile","target":"."},
    {"id":"show-baseline","label":"Show baseline copy","kind":"openFile","context":["path"]}]}}
```

- `adapter.id` is 2–32 lowercase letters, digits or hyphens, starting with a letter; `git` and `svn` are reserved. `name` is one line of 1–40 characters, shown wherever UAM names the system.
- `capabilities` uses the stable names of UAM's [`VcsCapability`](../../src/common/vcs/vcs_provider_declaration.h) (`VcsCapabilityId`), so an adapter's declaration fills the same place as Git's and SVN's built-in `VcsProviderDeclaration`. Each name may appear once.
- A `protocolVersion` other than 1, an unknown name, a name version 1 does not allow, or more than 8 actions makes UAM refuse the adapter, with one line naming the problem.

| Capability | Version 1 | Methods |
|---|---|---|
| `status` | Allowed | `vcs/status` |
| `diff` | Allowed | `vcs/diff` |
| `history` | Allowed | `vcs/history` and `vcs/revisionDiff`, matching UAM's History, which includes one revision's patch for a path |
| `branchList` | Allowed | `vcs/branchList` |
| `commit`, `update`, `branchCreate`, `branchSwitch`, `merge` | Not allowed; their methods must be refused | Defined in a later version |
| `chatComparison`, `revisionComparison`, `workspaceIsolation`, `originComparison`, `openIn` | Not allowed | UAM-side features with no adapter method yet; an adapter offers its own open actions above |

## Methods

Every path an adapter returns is relative to the repository root, uses `/`, contains no `.`, `..` or empty parts, and does not start with a letter and a colon (a Windows drive); that includes `previousPath` and the paths in history entries. Every method of a capability the adapter did not declare must fail with `-32601`, exactly like an unknown method. The result fields map to UAM's own structures, which UAM fills from them: it keeps its own status codes and repository-path forms.

**`vcs/detect`** (always): `{"path": "/absolute/folder"}` → `{"repository": true, "root": "/absolute/root"}` or `{"repository": false}`. The root contains the path. Called for the workspace and for unrelated folders; claiming a folder that is not a repository is a conformance failure. UAM never uses the reported root as a security boundary: action targets are always checked against the workspace.

**`vcs/status`** (`status`): `{"includeLineStats": false}` → `{"branchOrRevision": "…", "files": [{"path": "a.txt", "status": "modified"}], "truncated": false}`. `status` is one of `added`, `modified`, `deleted`, `renamed`, `untracked` or `conflicted`; a `renamed` entry adds `previousPath`. With `includeLineStats: true`, entries may add `additions` and `deletions` (non-negative integers) or `binary: true`, and list the same files. These map to UAM's `VcsChangedFile`.

**`vcs/diff`** (`diff`): `{"path": "a.txt"}` → `{"patch": "unified diff text", "binary": false}`, or `{"patch": "", "binary": true}`, or `{"patch": "", "tooLarge": true}` when the reply would not fit in `maxMessageBytes`. A path with no changes fails with `-32002`.

**`vcs/history`** (`history`): `{"limit": 50, "before": "cursor", "search": "text"}`, where `before` and `search` are optional and `limit` is 1–200 → `{"entries": [{"revision": "42", "author": "…", "date": "2026-11-23T10:00:00Z", "message": "…", "paths": [{"action": "M", "path": "a.txt"}]}], "next": "cursor or empty"}`. Newest first, at most `limit` entries, `date` in ISO 8601; a page never repeats a revision of an earlier page. These map to UAM's `VcsHistoryEntry`.

**`vcs/revisionDiff`** (`history`): `{"revision": "42", "path": "a.txt"}` → the same shape as `vcs/diff`, for the patch that revision applied to that path. A path the revision did not change fails with `-32002`.

**`vcs/branchList`** (`branchList`): `{}` → `{"branches": [{"name": "main", "current": true}]}`. Names are unique; at most one is current.

**`actions/resolve`**: see actions below.

**`shutdown`**: no params → `null`.

## Actions

An action is a button UAM shows for the adapter, for example "Open in web UI". It can only show something: there is no kind that runs a command, and neither kind can be used to start a program.

| Field | Rule |
|---|---|
| `id` | Same rule as `adapter.id`, unique within the adapter |
| `label` | One line, 1–32 characters |
| `kind` | `openUrl` or `openFile`; any other kind makes UAM refuse the adapter |
| `target` | For a fixed action: the URL or file |
| `context` | For an action that depends on what is selected: a list of `path` and/or `revision`. UAM calls `actions/resolve` with `{"actionId": "…", "context": {"path": "a.txt", "revision": "42"}}` when the button is pressed, and the adapter answers `{"kind": "openFile", "target": "…"}` |

An action has either `target` or `context`, never both.

- **`openUrl`** opens an absolute `http` or `https` URL with a host and no user name or password in the default browser.
- **`openFile`** shows a file or folder inside the workspace in the system file manager (Finder, File Explorer or the desktop's file manager): the item, file or folder, is selected in its parent folder and never opened. UAM never hands it to the operating system's default handler, because for a program or launcher (`.exe`, `.bat`, `.lnk`, `.url`, `.app`, `.command`, `.webloc`, `.desktop` and others) that would run it, and a repository's files are not trusted. The target is `.`, a normalized path relative to the workspace, or an absolute path inside it; UAM checks the text first, refusing network paths and anything that leaves the workspace, then checks again after resolving links, and the item must exist.

UAM checks every target, fixed or resolved, before using it, and shows one line instead when it fails. A resolved `kind` must match the declared one. An adapter must refuse an `actions/resolve` path that is not one of its own changed files or that leaves the workspace. David confirmed both limits: a file action only reveals the item in the file manager and never opens it in an application, and a URL is `http` or `https` only, with no scheme that opens a desktop client.

## Approval for writes

Version 1 has no writing methods, so nothing an adapter does needs approval beyond its registration. The writes a later version adds follow David's rule of 2026-11-23 for [remote commits](../providers/permissions/permissions.md#remote-commits), actions that permanently commit somewhere other than the person's computer: a commit to a server, creating a remote branch or tag, or anything else that publishes. UAM sends such a request only after the person has explicitly approved that one action, in every permission level below YOLO (which has no checks, as David decided on 2026-12-01), unless a hidden advanced setting turns the rule off. An adapter cannot raise its own trust: it only acts on requests, and a write it performs without one breaks the protocol, which a later conformance version should check the way it checks the read-only guarantee today.

## Errors

Errors use JSON-RPC error objects. `message` is one plain line of at most 200 characters that UAM can show the person, prefixed with the adapter's name, through the notification system. It must not contain addresses (URLs or host names), credentials, stack traces or paths outside the workspace; the details belong on standard error, which goes to the diagnostic log.

| Code | Meaning |
|---|---|
| `-32700` | The line was not valid JSON (answer with `"id": null` and keep running) |
| `-32600` | Not a valid request, or a request before `initialize` |
| `-32601` | Unknown method, or a method of a capability the adapter did not declare |
| `-32602` | Invalid params |
| `-32603` | The adapter failed unexpectedly while handling the request |
| `-32001` | The folder is not a repository of this kind |
| `-32002` | The path has no changes (or no such item for an action) |

## Conformance

Run the runner with the adapter command exactly as it would be registered, with absolute paths, against a repository of the adapter's kind that has at least one changed file:

```bash
python3 tools/vcs-adapter/conformance.py --workspace /path/to/repository -- /absolute/path/to/adapter --its-args
```

The runner launches the adapter the way UAM will (the minimal environment, an empty start folder, the limits above) and in its own process group, prints one line per check and exits 0 only when none fails; `--json FILE` also writes the report. A stopped adapter's process tree is killed and the adapter is restarted for the remaining checks, so one fault does not hide others, and the last line it wrote to standard error is shown as a note. A result of the wrong shape, including one nested too deeply to read, fails the check it arrived in, and output is printed as UTF-8 whatever the console's code page. The runner kills a tree with `taskkill /T` on Windows rather than a Job Object, so there it cannot catch a child whose adapter has already exited; on macOS and Linux it kills the process group. `--allow-clean` accepts a workspace with no changes, at the cost of weaker checks. An adapter that wraps a system whose reads rewrite its own metadata should avoid that (for Git, `GIT_OPTIONAL_LOCKS=0` or `git --no-optional-locks`); where that is impossible, `--exclude .git` leaves the metadata folder out of the read-only comparison. The checks are:

| Check | Passes when |
|---|---|
| `handshake` | `initialize` answers in time with a valid version, adapter, capabilities and at most 8 actions |
| `detect` | The workspace is detected with a root containing it, and an empty unrelated folder is not |
| `capability:<name>` | Each declared capability's methods answer with valid results: status lists at least one changed file, with relative, normalized and unique paths; the first ten changed files each have a diff; a path with no changes fails with `-32002`; history pages respect the limit, do not repeat and list valid paths, and `vcs/revisionDiff` answers for listed files |
| `refuses:<name>` | Every method of each undeclared version 1 capability, and every writing method, fails with `-32601` |
| `actions` | Every fixed target passes UAM's checks against the workspace; every context action resolves for a changed file, to a target that passes and keeps its kind; context paths that leave the workspace are refused; an undeclared action is not resolved |
| `errors` | Unknown methods give `-32601`, invalid params `-32602`, and a malformed line `-32700` with the adapter still answering afterwards |
| `error-messages` | Every error message seen was one plain line of at most 200 characters with no URL or IP address (a bare host name cannot be told from other dotted text, so authors check that themselves) |
| `shutdown` | The adapter exits with code 0 within 2 s after `shutdown`, and within 2 s when its input closes |
| `read-only` | Nothing in the workspace changed during the run |

Crashing, hanging, oversized output or output nested more than 64 levels deep, writing anything else to standard output, answering with the wrong id and leaving a child process running are each contained: the first five fail the check in progress with the reason, the child is killed with the rest of the tree, and a flood of standard error is drained without blocking the adapter.

**Results, 2026-11-23** (Linux, Python 3.13): the sample adapter passes all 15 checks, including a diff too large for the self-test's 1 MiB message limit, which it answers with `tooLarge`. `selftest.py` passes 30 of 30 cases in about 41 s, and three copies run at once beside four busy processes also passed. Four cases must pass: the sample, a correct history implementation, an error message in Japanese printed through a `cp1252` console, and a standard-error flood of about 4 MB. Twenty-six faults must each fail the expected check: crash, hang, oversized message, standard-output noise, wrong id, an escaping status path, a malformed status field, an empty status, history with an escaping path, slow handshake, a declared reserved capability, a declared capability that fails, an undeclared capability answered, a `javascript:` URL action, an action file outside the workspace, a root of `/` with a fixed target at `/`, an action that never resolves, an action that resolves a hostile path, a run-command action, a multi-line error message, an error message with an address, a workspace write, ignoring shutdown, a grandchild process that must not outlive a hung adapter, a reply nested 100,000 levels deep, and a grandchild left behind by an adapter that then crashes. The last runs only on macOS and Linux, for the `taskkill` limit above.

**Results, 2026-12-25** (Linux, Python 3.11, 3.13 and 3.15): `selftest.py` passes 33 of 33 cases. The runner now counts the levels itself, because Python 3.15 with a large stack reads 100,000 levels without an error. Three cases are new: a reply of 64 levels must pass, one of 65 must fail, and one cut off inside a string full of escaped quotes must fail at once.

**Results, 2026-12-26** (Linux, Python 3.11): `selftest.py` passes 42 of 42 cases. New are a lone surrogate, a `NaN`, a target beside a `null` context, a repeated context, a control character in a name or label, and a URL with a backslash or an empty user name, which must fail as they do in UAM, and a file name such as `1:notes.txt`, which must pass.

## In UAM, version 1

Builds with `UAM_ENABLE_VCS_ADAPTERS` implement the launch and transport above in [`vcs_adapter_provider`](../../src/app/vcs_adapter_provider.h). UAM keeps one process per adapter and workspace for the app's lifetime and starts it on the first request after the person chooses the adapter in the commit panel, only after checking the Settings approval in full (every covered file hashed again). The process starts in its own empty folder under UAM's data folder, removed when it stops; at exit UAM stops every idle adapter, and any folder left behind (an adapter busy at exit, or a crash) is removed the next time UAM starts an adapter. On macOS and Linux it starts through `env -i` with only the variables listed above. Every request has the time, size and nesting limits above, standard error is drained in bounded passes so it cannot hold up the answer or the limit, and a reply that is not the answer to that request stops the adapter. A stop (crash, hang, oversized, too deeply nested or unreadable reply) writes the adapter's last standard-error line to the diagnostic log, shows the one plain line through the notification system as an error and marks that workspace's changes unknown; the next request the person makes starts the adapter again, never a refresh UAM makes by itself, and after three stops within ten minutes it stays off for that workspace, and the request says so, until **Turn back on** in Settings. An adapter refused at the handshake (an action that runs a command, more than 8 actions, a capability version 1 does not allow) is not counted as a stop, and the refusal stands without starting it again until its registration changes. An adapter that answers `initialize` with an error is stopped too, uncounted, and the next request starts it afresh. Removing an adapter in Settings ends a request in flight without counting a stop and stops its processes on a thread of their own. After a changed registration, such as an adapter allowed again, each workspace's old process is stopped at its next request, before the new one starts. Neither is ever started again. The launch check covers every registered workspace folder, like Settings. A remote (SSH) chat is refused before any adapter is looked up. A phone connected through the mobile companion is offered no adapters, and a request from it that names one is refused.

Requests to adapters run on their own threads, one lane per adapter and workspace, not on the threads Git and SVN reads share, so a hung adapter delays only its own requests and nothing waits for it when UAM quits: before CEF shuts down, every request in flight returns at once and its lane posts no answer. One request runs at a time in each lane; a newer request of the same kind replaces one still waiting, which is answered as replaced.

A status read during which the adapter stops answers with the notice; a diff, history, revision patch or **Open in** request fails with bridge error 502 instead, and the panel then treats both alike. Every other failure keeps its own message and leaves the shown changes in place.

Status, a file's diff, history and one revision's patch reach the commit panel; it greys Commit and Generate commit message with the reason "This version-control system is read-only in UAM." Fixed actions appear in its **Open in** menu: a URL opens through the page's existing external-link route after UAM's check, and a file or folder is selected in the file manager after the workspace check with a select-only reveal, never opened, because opening a folder such as `Tool.app` would run it; an item that has gone by then is refused rather than answered by opening its parent folder. Every writing request that names an adapter (commit, update, resolve, merge, origin, commit message, SVN-through-Git Pull and Publish, discarding a chat copy's changes and rolling back a turn) is refused; the chat branch picker never sends one.

**Not yet implemented:** actions that need a selected path or revision (`context`) are not offered; no UAM view shows an adapter's branch list, although `vcs/branchList` is read and checked; on Windows the adapter inherits UAM's environment, because the platform launcher has no option to start a program with only the listed variables; the process tree on Windows is the launcher's Job Object. Adapters are not `VcsProvider` implementations: the provider interface is static and mostly Git and SVN operations (commit, isolation, branch switching), so the bridge sends a request that names an adapter (`adapterId`) to the adapter's read-only handlers.

## Later slices

- **In UAM:** context actions in the commit panel, an adapter's branch list in the branch picker, the minimal environment on Windows and adapters on SSH workspaces. The registration, launch and read-only panel above need Claude review and David's approval under [AGENTS.md](../../AGENTS.md).
- **Protocol version 2:** writing operations (commit, update, branch creation and switching), cancellation of a long request, and progress.
- **Custom AI providers:** the matching recipe uses generic ACP ([#523](https://github.com/davidtaylor6130/Universal-Agent-Manager/issues/523)), not this protocol.
- **Recipe package:** a template project and an author-facing page built from this one.

## Decisions

David answered this page's questions on 2026-11-23; each answer is applied above and [recorded in the documentation review](../documentation-review.md#extension-adapters).

| Question | Answer |
|---|---|
| May a file action open a document in its default application? | No: file actions only reveal a workspace file in the file manager |
| May action URLs use other schemes? | No: `http` and `https` only |
| What does approving an adapter cover? | Its executable and its own install folder; any change to either asks again |
| Do adapters run on SSH workspaces? | Not in version 1; local only, SSH later |
| The restart rule after a stop | As proposed: restart on the next request; off after three stops in ten minutes until turned back on |
| Approval for writes | Every write that commits outside the person's computer needs explicit approval by default in modes below YOLO, following the [2026-12-01 decision](../documentation-review.md#yolo-has-no-checks) |
