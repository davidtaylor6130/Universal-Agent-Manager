# Copilot SDK protocol 4 assessment

Source assessment, first written 2026-11-23 and updated 2026-12-22 when UAM gained protocol 4 support. Nothing here comes from an authenticated account or a real prompt, and it does not establish acceptance. The product behaviour is in [GitHub Copilot CLI](../providers/copilot/copilot.md#sdk-protocol).

## Sources

- `@github/copilot-linux-x64` 1.0.112 (protocol 3) and 1.0.113, 1.0.114, 1.0.120 and 1.0.128 (protocol 4) from npm, inspected without a session. Each executable embeds a package with the bundled `copilot-sdk`, JSON schemas and the native `runtime.node`.
- 1.0.128 publishes the exact setup request as `runtime-contracts.schema.json` (`ProtocolSessionCreateRequest` and `ProtocolSessionResumeRequest`), which allows no other keys. UAM's create and resume requests validate against it; the protocol 3 shape does not.
- Unauthenticated `ping` and `status.get` calls: 1.0.112 answers protocol 3 and 1.0.128 answers protocol 4.

A server answers `ping`, `connect` and `status.get` with its one protocol number and has no negotiation. A client does not send its protocol version.

## Session setup

Method names are the same in both protocols, and the results and events UAM reads from `models.list`, `account.getQuota`, `session.send`, `session.abort`, `session.model.*`, `session.history.compact`, `session.permissions.*`, `session.ui.handlePendingExitPlanMode`, `session.managedSettings.get`, `session.metadata.snapshot` and `session.tools.*` only gained fields.

`session.create` and `session.resume` parameters moved from flat keys to groups. UAM builds and extends the request with the flat names, then regroups it once, in the last step before it is written to a CLI that reported protocol 4:

| Protocol 3 | Protocol 4 |
|---|---|
| `requestPermission` | `permissions.request` |
| `requestUserInput`, `requestExitPlanMode` | `interaction.requestUserInput`, `interaction.requestExitPlanMode` |
| `streaming`, `includeSubAgentStreamingEvents` | `events.streaming`, `events.includeSubAgentStreamingEvents` |
| `mcpServers`, `envValueMode` | `mcp.servers`, `mcp.envValueMode` |
| `availableTools`, `excludedTools` | `tools.availableTools`, `tools.excludedTools` |
| `reasoningEffort` | `inference.reasoningEffort` |
| `managedSettings` | `policy.managedSettings` |
| `enableFileHooks`, `hookDirectories` | `hooks.enableRepositoryHooks`, `hooks.directories` |
| `toolFilterPrecedence: "excluded"` | not sent; an excluded tool always wins |

A key without a group keeps its flat name, so the CLI reports it instead of UAM dropping it. The native runtime contains the error "Session option '…' has moved to '…' in protocol 4; update the SDK or request payload", and from 1.0.120 also a migration table for the old names.

## Permissions

Copilot still raises `permission.requested` and waits for `session.permissions.handlePendingPermissionRequest` with `approve-once`, `reject` or `user-not-available`. A sub-agent's request arrives on the same session. `program.permission_requested` carries the same request data, so UAM answers it the same way.

- Without `permissions.request`, the SDK documents that a request needing approval is denied.
- Setup can choose `permissions.mode`. When it is absent, a new session takes Copilot's default and a resumed session its previous mode. `allow-all` approves tools without asking, so UAM sends `manual` and checks `permissionModeResult` and `session.permissions_changed`.
- `extension-launch` is a new request kind, and a shell request can be marked `readOnly`.
- `managedApprovalRequired` can be set on `promptRequest` alone; UAM reads both places.

## Events

- `parentToolCallId` is gone from `assistant.message`, `assistant.message_delta`, `assistant.usage`, `tool.execution_start` and `tool.execution_complete`. The event's `agentId` remains, and `subagent.started` ties that id to its tool call, so UAM looks the parent up there.
- `tool.execution_partial_result` is replaced by `tool.shell_output`, which appends `text` and counts `sequence` from 0. CLI 1.0.112 can send both for the same output; UAM shows it once. CLI 1.0.60 describes the older event as an incremental chunk and 1.0.112 as a merged snapshot, so UAM prefers `tool.shell_output` whenever a CLI sends it. The completed result replaces the live text.

## Unknown without a live run

- That a signed-in session on each protocol accepts the setup, streams, asks for approval and resumes.
- Which mode a session starts in when setup asks for `manual` under an organisation policy.
- Whether a `hook` request accepts `approve-once`. Copilot's own screen answers it with `approved` in both versions.
- When Copilot raises `program.permission_requested`.
- How often `tool.shell_output` is sent for a very chatty command. UAM stops the live preview for a message that already holds 32,768 events and keeps the turn running.
