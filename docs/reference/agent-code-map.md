# Previous agent code map

> Retained technical navigation from the trial base, not current repository instructions. [AGENTS.md](../../AGENTS.md) and the [feature guide](../README.md) take precedence. Source locations and historical behaviour need rechecking; known conflicts are recorded in [Documentation review](../documentation-review.md).

# UAM Project Guide

## Project Overview

Universal Agent Manager (UAM) is a native desktop AI chat and agent application. The C++ backend owns provider runtimes, local persistence, process management, and the CEF window. The React frontend in `UI-V2/` is loaded from bundled files inside CEF and talks to C++ through `window.cefQuery` and `window.uamPush`.

System design pages and the repository documentation map are indexed in [docs/README.md](../README.md). Keep them aligned with the source, and preserve the UI contract in `docs/ui/design-language.md` and `docs/ui/settings.md`.

UAM has structured chat routes for all six providers through provider-specific stdio protocols: Gemini/OpenCode/Copilot ACP, Codex app-server and Claude/Antigravity native stream JSON. All six also have an xterm.js native CLI View path. David confirmed Antigravity’s inclusion in both views on 2026-10-16.

## Architecture

```text
src/                                 C++ backend (CMake target: universal_agent_manager)
  main.cpp                           CEF multiprocess entry (Windows: RunWinMain for bootstrap.exe) and Application::Run
  app/
    application.*                    App lifecycle, CEF init, polling loop
    chat_domain_service.*            Chat CRUD, selection, branching, sorting
    chat_lifecycle_service.*         Chat/folder delete and runtime cleanup
    goal_service.*                   Goal mode: continuation/review prompt composition
    git_worktree_service.*           Per-chat git worktree create/discard/port
    markdown_store_service.*         Markdown notes store (list/create/reveal)
    memory_service.*                 Durable memory extraction and recall preface
    memory_library_service.*         Memory library browse + scan candidates
    native_session_link_service.*    Native session/thread id linking
    persistence_coordinator.*        Save/load chats, folders, and settings
    provider_model_catalog_service.* OpenCode/Codex model catalog (async refresh, cache)
    provider_resolution_service.*    Provider lookup for chats and defaults
    provider_worker_command.*        Batch worker argv + PATH env (registry dispatch)
    runtime_orchestration_services.* Native history sync and provider request dispatch
    vcs_commit_service.*             VCS status/diff/commit + commit-message generation
    vcs_provider.h                   Git/SVN provider interface behind vcs_commit_service and the chat branch picker
    svn_history.*                    SVN log paging, per-revision patch, update, conflict leftovers and resolve, status parsing and branch origin behind the SVN provider
    svn_failure.*                    One-line SVN failure messages (credentials, out of date, most specific E line); sanitised svn error lines to the log
    svn_branch_service.* / svn_branch_process.cpp  Composer SVN folder discovery and switch; RunSvn-backed runner
    svn_git_mirror_service.* / svn_git_mirror_process.cpp  SVN through a Git mirror (#521): create, ignore rules, Pull; argv-only runner
  cef/
    uam_cef_app.*                    Browser-process CefApp, command line switches
    uam_cef_renderer_app.*           Subprocess CefApp, renderer router (window.cefQuery)
    uam_cef_helper_main_mac.cpp      Sandboxed macOS helper entry point
    uam_cef_client.*                 CefClient, navigation, context menu, keyboard
    uam_query_handler.*              JS to C++ bridge action dispatch
    state_serializer.*               AppState to frontend JSON
    cef_push.*                       PushStateUpdate / PushCliOutput
  common/
    chat/                            Local chat/folder storage and branch metadata
    config/                          Settings and frontend action metadata
    models/                          Chat, message, folder, provider, memory models
    paths/                           Data-root and provider-history paths
    provider/gemini/                 Gemini CLI runtime and JSON history loader
    provider/codex/                  Codex CLI runtime and thread-id helpers
    provider/claude/                 Claude Code CLI runtime
    provider/opencode/               OpenCode CLI runtime and local history
    provider/copilot/                GitHub Copilot CLI runtime
    provider/runtime/                IProviderRuntime registry, internal helpers, build config
    runtime/acp/                     ACP/app-server session runtime (gemini/codex/claude/opencode/copilot)
    runtime/terminal/                PTY launch, polling, lifecycle, sync helpers
    platform/                        macOS and Windows process/PTY services

UI-V2/                               React frontend (Vite + TypeScript)
  src/
    App.tsx                          Root component and copy fallback install
    ipc/cefBridge.ts                 window.cefQuery wrapper and CEF detection
    store/useAppStore.ts             Zustand store, CEF bootstrap, uamPush handler
    components/layout/               AppShell, Sidebar, MainPanel
    components/views/                ChatView and CLIView
    components/sidebar/              Folder tree, search, new-chat modal
    components/settings/             SettingsModal
    components/shared/               Logo and theme toggle
    types/                           session, message, provider
    utils/                           Clipboard and theme helpers
```

## CEF IPC Protocol

### JS to C++

```json
{ "action": "<name>", "payload": { "...": "..." }, "requestId": "optional-id" }
```

Current bridge actions, grouped by domain (the live dispatch table is `UamQueryHandler::DispatchAction` in `uam_query_handler.cpp`):

| Action | Purpose |
| --- | --- |
| `getInitialState` | Return full serialized app state |
| `selectSession` | Select a chat |
| `getChatMessages` | Return messages for a chat |
| `promoteChatHistoryRead` | Move a chat's queued hover warm-up read to the user-blocking lane |
| `getUsageHistory` | Query host-scoped usage history with immutable byte-bounded snapshot continuation |
| `createSession` | Create a chat in a workspace folder with a provider |
| `openNativeSessionChat` | Open a chat backed by a discovered native session |
| `listGeminiChildConversations` | List attested child journals stored under one Gemini parent, locally or through the host helper's `provider.history.children` request |
| `renameSession` | Rename a chat |
| `setChatPinned` | Pin or unpin a chat |
| `setChatProvider` | Switch between enabled providers |
| `setChatModel` | Set ACP/Codex model id for a chat |
| `setChatCodexOptions` | Set Codex per-chat options (reasoning effort, etc.) |
| `setChatApprovalMode` | Set ACP approval mode (`default` or `plan`) |
| `setChatAutoApproveCommands` | Toggle per-chat command auto-approval |
| `setChatMemoryEnabled` | Toggle memory extraction/recall per chat |
| `setMemorySettings` | Persist memory defaults, idle delay, recall budget, worker bindings |
| `setProviderChatDefaults` | Persist per-provider default chat settings |
| `setEditorSettings` | Persist external editor presets/associations |
| `refreshCliProviderVersion` | Probe installed CLI provider version |
| `applyCliProviderVersion` | Install/switch a CLI provider version |
| `browseMarkdownStoreDirectory` | Native picker for the markdown store root |
| `setMarkdownStoreDirectory` | Persist the markdown store root |
| `listMarkdownStoreEntries` | List markdown store entries |
| `createMarkdownStoreEntry` | Create a markdown store entry |
| `revealMarkdownStoreEntry` | Reveal a markdown entry in the OS file manager |
| `deleteSession` | Delete a chat and reconcile branch children |
| `createFolder` | Create a one-level workspace folder |
| `renameFolder` | Rename/update a workspace folder |
| `deleteFolder` | Delete a folder and its chats |
| `toggleFolder` | Collapse/expand a folder |
| `browseFolderDirectory` | Native folder picker |
| `searchChatMessages` | Full-text search across chat messages |
| `listMemoryEntries` | List durable memory entries |
| `readMemoryEntry` | Read an entry's complete `## Memory` body by scoped entry ID; accepts `{scopeType, folderId, entryId}` and returns `{content}` (remote entries report that only the preview is available) |
| `createMemoryEntry` | Create a durable memory entry |
| `deleteMemoryEntry` | Delete a durable memory entry |
| `openMemoryRoot` | Open the memory root in the OS file manager |
| `revealMemoryEntry` | Reveal a memory entry in the OS file manager |
| `openWorkspaceDirectory` | Open the chat workspace in the OS file manager |
| `openWorkspaceEditor` | Open the workspace in the configured editor |
| `openWorkspaceTerminal` | Open the workspace in a terminal |
| `getChatWorktreeStatus` | Return git worktree status for a chat |
| `createChatWorktree` | Create a per-chat git worktree |
| `discardChatWorktreeChanges` | Discard changes in a chat worktree |
| `portChatWorktreeChanges` | Port worktree changes back to the base branch |
| `answerWorktreeCleanup` | Answer about an unused worktree that holds work: `{id, state, answer}` with `told`, `keep`, `remove` or `saveChanges`; refused when `state` no longer matches |
| `restoreChatWorktree` | Put back a chat's worktree that was reduced to its changed files |
| `getVcsCommitStatus` | Return VCS status for the commit panel |
| `getVcsFileDiff` | Return a file diff for the commit panel |
| `commitVcsChanges` | Commit staged changes |
| `resolveVcsConflict` | Mark one conflicted SVN path resolved (`working`, `theirs-full` or `mine-full`) |
| `mergeVcsBranch` | List what the workspace can merge from (`sources`), merge a local branch into the chat's current Git branch (`branch`), or abort the merge in progress (`abort`) |
| `getVcsHistory` | Return one page of revision history for the commit panel |
| `getVcsRevisionDiff` | Return the patch one revision applied to a path |
| `updateVcsWorkspace` | Update the working copy to the latest revision |
| `getVcsOrigin` | Relate a branch or tag to the path it was copied from, for the history graph (copy point, its own revisions, the origin's) |
| `cancelVcsRequest` | Stop a history, revision-diff, branch-origin or update request in flight |
| `generateVcsCommitMessage` | Generate a commit message via a worker |
| `listMemoryScanCandidates` | List chats eligible for a memory scan |
| `scanCurrentChats` | Run a memory scan over current chats |
| `startCliTerminal` | Start the xterm.js CLI fallback PTY |
| `stopCliTerminal` | Stop a CLI terminal |
| `resizeCliTerminal` | Resize the PTY |
| `writeCliInput` | Send bytes to the PTY |
| `stageChatAttachments` | Stage file attachments for the next prompt |
| `sendAcpPrompt` | Send a structured chat prompt |
| `cancelAcpTurn` | Cancel an active structured turn |
| `resolveAcpPermission` | Resolve a provider permission request |
| `resolveAcpUserInput` | Answer provider-requested user input |
| `stopAcpSession` | Stop a structured provider process |
| `treatRemoteStopAsStopped` | `{chatId}`; the user's override of a remote stop that stayed unconfirmed past the offer delay. Desktop only |
| `writeClipboardText` | Native clipboard write, limited to 1 MiB |
| `setTheme` | Persist UI theme |
| `setGoal` | Create/update a chat goal |
| `updateGoalStatus` | Update a goal's status |
| `setActiveGoal` | Set the active goal for a chat |
| `removeGoal` | Remove a goal |

C++ returns raw JSON in `cb->Success()`. `UI-V2/src/ipc/cefBridge.ts` wraps that into the frontend response shape.

`getUsageHistory` starts with `refreshId`, `executionHostId` (`local`, a configured host ID, or `*` for all machines), `startMs`, `endMs`, `windowDays` (0, 1, 7, 30 or 90), and optional `priceOverrides`. All Time (`windowDays: 0`) requires `startMs: 0`. The handler returns complete usage JSON when it fits the 2 MiB response bound; otherwise it returns `usagePage: 1`, `snapshotId`, `refreshId`, `offset`, `nextOffset`, `totalBytes` and a UTF-8 `chunk` of at most 256 KiB.

For continuation, repeat the original query payload with the returned `snapshotId` and exact `nextOffset` as `offset`; stop when `nextOffset` is null, assemble every chunk, then parse the complete JSON. Snapshot ownership includes the browser, original query, configured host connection and data root; snapshots expire after 120 seconds, and a newer initial query replaces that browser's snapshot. Invalid continuation shapes fail with 400; stale, expired or changed ownership fails with 409 and requires a fresh query. Contract sources: `src/cef/usage_handlers.cpp`, `src/common/usage/history_transport.h`, and `UI-V2/src/services/usageHistory.ts`.

### C++ to JS

| Type | Purpose |
| --- | --- |
| `stateUpdate` | Full serialized app state |
| `cliOutput` | Base64 PTY output bytes for xterm.js |

The store registers `window.uamPush` at module load time so early `OnLoadEnd` pushes are not missed.

## Provider Runtimes

Provider ids: `gemini-cli`, `codex-cli`, `claude-cli`, `opencode-cli`, `copilot-cli` (aliases in `provider_ids.h`). Each runtime implements `IProviderRuntime` and is resolved through `ProviderRuntimeRegistry`. The interface owns `BuildInteractiveArgv` (terminal), `BuildStructuredLaunchArgv` (ACP/app-server launch), and `BuildWorkerArgv` (batch worker) so adding a provider plugs in at one place.

- `gemini-cli`: interactive `gemini`, structured `gemini --acp`, native history in Gemini JSON files under the workspace-mapped Gemini tmp directory.
- `codex-cli`: interactive `codex --no-alt-screen` (or `codex resume --no-alt-screen <thread>`), structured `codex app-server --listen stdio://`, local JSON chat storage.
- `claude-cli`: interactive `claude`, structured `claude -p --output-format stream-json --input-format stream-json --verbose`, local JSON chat storage.
- `opencode-cli`: interactive `opencode`, structured `opencode acp` (generic ACP, `session/load`, model via `session/setModel`), batch worker `opencode run --model <id> <prompt>`, local JSON chat storage.
- `copilot-cli`: interactive `copilot`, structured `copilot --acp --stdio` (generic ACP), local JSON chat storage.

CMake options (all default `ON`):

```bash
-DUAM_ENABLE_RUNTIME_GEMINI_CLI=ON
-DUAM_ENABLE_RUNTIME_CODEX_CLI=ON
-DUAM_ENABLE_RUNTIME_CLAUDE_CLI=ON
-DUAM_ENABLE_RUNTIME_OPENCODE_CLI=ON
-DUAM_ENABLE_RUNTIME_COPILOT_CLI=ON
-DUAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI=ON
```

Disabling a flag excludes that runtime from the registry. Removed runtime flags for old structured providers, Ollama, and RAG intentionally fail configuration.

## Build System

```bash
npm --prefix UI-V2 ci
npm --prefix UI-V2 run test
npm --prefix UI-V2 run build

# Local build without packaged SSH helpers; see docs/building.md to package them.
cmake -S . -B Builds -DUAM_PACKAGE_REMOTE_RUNNERS=OFF
cmake --build Builds --config Release
```

CMake downloads nlohmann/json and the platform CEF binary with FetchContent, builds `UI-V2`, and copies the frontend into the packaged app:

- macOS: `Contents/Resources/UI-V2/dist/`
- Windows: next to the executable at `UI-V2/dist/`

The canonical app outputs are:

```text
Builds/universal_agent_manager.app
Builds/Release/universal_agent_manager.exe   (CEF's bootstrap.exe; loads universal_agent_manager.dll beside it)
```

Tests:

```bash
cmake -S . -B Builds/tests -DCMAKE_BUILD_TYPE=Debug -DUAM_BUILD_TESTS=ON -DUAM_PACKAGE_REMOTE_RUNNERS=OFF
cmake --build Builds/tests --config Debug
ctest --test-dir Builds/tests -C Debug --output-on-failure
```

## Persistence

```text
<data-root>/
  settings.txt
  folders.txt
  chats/
    <chat-id>.json
    <chat-id>.json.bak
  memory/
    Failures/
      AI_Failures/
      User_Failures/
    Lessons/
      AI_Lessons/
      User_Lessons/
```

Data root resolution:

1. `UAM_DATA_DIR`
2. OS default app-data location
3. Temp fallback
4. Relative `data` only if no temporary directory can be resolved

Workspace-local memories are stored at `<workspace>/.UAM/`.

## Security Notes

- Bridge messages are accepted only from the trusted bundled `uam://app/` origin and the main frame.
- Renderer-side `window.cefQuery` is injected only for the trusted UI URL.
- External `http`, `https`, `mailto`, `ftp`, and `tel` navigation is blocked in CEF and handed to the OS.
- Chromium web security remains enabled; the bundled UI uses the private `uam://app/` scheme with validated resource access, not unrestricted file-origin loading.
- JavaScript clipboard access is enabled, and app copy paths prefer the native `writeClipboardText` bridge in CEF.
- DevTools/view-source shortcuts are blocked; the context menu is reduced to Copy when there is selected text.

See `docs/security-enterprise.md` for the enterprise checklist and known gaps.

## UI Design

React/UI changes follow `docs/ui/design-language.md`; settings pages also follow `docs/ui/settings.md`. Update those documents with any deliberate design change.

## Common Gotchas

1. `UI-V2/dist/` in the source tree is not the packaged output. CMake writes the build-tree frontend bundle and copies it into the native app.
2. `window.uamPush` must stay registered outside React effects so initial state pushes are not missed.
3. Gemini history discovery depends on workspace folders and Gemini's project tmp mapping.
4. Codex resume uses provider-valid thread IDs. Historical fresh-session retry is implementation behaviour, not permission to claim uninterrupted native continuity after a failed resume; follow the current resume agreement.
5. CEF helper bundles and codesigning on macOS are generated by the CMake post-build steps.
6. The build directory restriction is intentional: use `Builds/` or a CLion `cmake-build-*` directory.
