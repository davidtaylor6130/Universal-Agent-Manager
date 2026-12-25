# App state and persistence

> Engineering reference retained from the trial base (`3a7c8477`, 2026-10-16). This records implementation detail and historical verification, not full feature acceptance. Start with the [feature guide](../../README.md); its agreements and [documented corrections](../../documentation-review.md) take precedence over stale claims here.

UAM keeps chat and settings data locally and projects a snapshot into React. `Application` owns the native app lifecycle and `PersistenceCoordinator` coordinates loading and saving. Chat, folder and settings models are shared by app services and serializers.

## Flow and invariants

At startup, paths retain the confirmed existing order: `UAM_DATA_DIR`, OS app-data, temporary storage, then relative `data` only if no temporary directory can be resolved. The coordinator loads settings, folders and chats; `StateSerializer` emits frontend state. Mutations go through domain services and repositories, then persist to the data root. Chat files have `.bak` companions. The backend is the authority for persisted values; frontend state is a working view reconciled from native replies and pushes.

Keep workspace ownership explicit when loading or saving chats. Do not move app data into the UI bundle or treat `UI-V2/dist` as source. A new persisted field needs model normalization, settings serialization, frontend state/action mapping and focused round-trip coverage.

## Ownership and checks

- Native lifecycle and orchestration: `src/app/application.*`, `src/app/persistence_coordinator.*`.
- Models, chat repository and settings: `src/common/models/`, `src/common/chat/`, `src/common/config/`.
- Data paths and state JSON: `src/common/paths/`, `src/cef/state_serializer.*`.
- Focused checks: `tests/core_*_tests.cpp` (chat repository and state serializer areas), `tests/state_workspace_snapshot_tests.cpp`, `tests/workspace_chat_save_ticket_tests.cpp`, `tests/storage_retention_tests.cpp`.

No measured whole-app persistence latency budget is recorded here. Keep writes bounded and preserve failure handling; use the focused tests before changing file formats or save ownership.

Cold summary regeneration atomically publishes caches derived from primary chat files without disk
durability syncs. Missing, corrupt or stale caches fall back to the primary file. Normal chat saves,
prepared saves and metadata-only summary updates remain durable; those summaries can hold recency,
attention and snooze values absent from the primary. Listing chats passes over the
newest messages a summary keeps for opening its chat quickly. The cold 1,000-chat catalogue has a one-second
service budget in `tests/interaction_performance_tests.cpp`, separate from whole-app startup.

Turn completion and provider exit keep durable chat writes out of the provider poll for a local chat:
the turn-end attention mark leaves its new values to the background transcript save that turn end has
just queued (which writes them to the primary and summary), and a local provider exit during a turn
queues its transcript save. Remote chats still save recovery metadata before the poll continues.

## Durable writes

Most durable files go through `AtomicWriteFileDetailed` in `src/common/utils/io_utils.h` (`WriteTextFile`, `WriteBinaryFile`, their `WithBackup` forms and, outside Windows, `WriteCacheFile`). Each write creates a private temporary beside the destination, writes and syncs it (`F_FULLFSYNC` on macOS, `fsync` elsewhere, `FlushFileBuffers` on Windows), renames it over the destination, syncs the directory on macOS and Linux and, when asked, keeps the previous primary as the `.bak` companion. Cache writes skip only the syncs.

Writers of the same destination through `AtomicWriteFileDetailed` are serialised by a lock for that destination, keyed by its absolute, lexically normal path (ASCII case folded on Windows and macOS). Writers of different destinations do not wait for each other, so a settings, folder or chat save on the UI thread does not queue behind an unrelated background write such as a usage snapshot. The lock table's own mutex is held only to find or retire an entry, never across disk I/O, a sync or a stage hook, and an entry is removed when its last writer leaves. The throttled abandoned-temporary sweep keeps its cached directory listings under a separate small mutex and reads the directory and removes files outside it. Links, non-ASCII case, Unicode normalisation forms and Windows extended-length prefixes are not unified, so two such spellings of one file are not serialised against each other; each write is still a complete temp-and-rename publication. Prepared publications that call `CommitSyncedAtomicTemp` directly (chat, folder, agent-run, memory and instruction saves among them) do not take this lock: they rely on their owners' own save ordering, and each is likewise a complete temp-and-rename publication.

Caller stage hooks run while their destination's lock is held, never under a process-wide lock. A hook may block, but must not perform durable writes: destination locks are not recursive and have no ordering, so a hook writing its own destination self-deadlocks and two hooks writing each other's destinations deadlock. `tests/chat_save_stall_tests.cpp` covers a write to one destination completing while another destination's write is blocked inside a hook, and concurrent writes to one destination staying serialised and intact.

## Computer-scoped defaults

`host_scoped_settings` persists optional provider defaults, the default new-chat provider and MCP server lists for configured SSH computers. Missing overrides inherit global values; an explicitly empty MCP list disables inherited servers for that computer. `scopeExecutionHostId` selects a configured SSH host, while an omitted, empty or `*` scope selects global settings. Invalid or removed hosts cannot become save targets, and loading settings removes obsolete host overrides.

`hostScopedSettingsValues` exposes resolved defaults to the frontend. Scoped saves change the selected host without replacing global settings; frontend saves send only changed provider fields and ignore replies for an obsolete scope. MCP projection filters servers belonging to other hosts, and provider context preparation uses the resolved launch host. New chats explicitly assigned to SSH computers initialize and fall back to the effective host defaults while preserving explicit user choices. Automatically routed chats retain creation-time inheritance markers for model, reviewer, reasoning and service tier when the host is unknown, then resolve those fields after host assignment. Failed assignment persistence restores the prior values and inheritance markers.
