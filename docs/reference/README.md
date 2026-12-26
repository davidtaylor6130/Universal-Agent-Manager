# Engineering reference

These pages preserve useful source-level details from the trial base, outside the short feature agreements. They can include historical verification and old implementation states. The [feature guide](../README.md) and [documented corrections](../documentation-review.md) take precedence; these references are not proof of current full support or user acceptance. Follow source and tests when changing implementation rather than copying historical receipts into feature paragraphs.

| Reference | Purpose |
|---|---|
| [Previous agent code map](agent-code-map.md) | Retained bridge/actions and source detail, not current instructions |
| [Source map](source-map.md) | Entry points for checking implementation routes |
| [Queue setting admission audit](nongeneric-queue-setting-admission.md) | Per-adapter mode, model and reasoning routes with isolated corrections, scoped fixtures and remaining verification |
| [Provider parity evidence](provider-runtime-parity.md) | Existing provider limits and investigation evidence |
| [Model catalogue scope](model-catalogue-scope.md) | Which providers' model lists are account-wide or per workspace, with runtime evidence, and how startup shares them |
| [Antigravity native history](antigravity-native-history-decision.md) | Pinned primary storage evidence, read-only reader, completeness limits and remaining upstream export dependency |
| [Antigravity runtime and goals](antigravity-runtime-goals.md) | CLI-conversation UAM goal lifecycle and all 26 capability source boundaries |
| [Copilot SDK protocol 4 assessment](copilot-sdk-protocol-4-assessment.md) | What protocol 4 (CLI 1.0.113 and later) changes on the wire, how UAM handles it and what a live check must settle |
| [OpenCode V2 protocol assessment](opencode-v2-protocol-assessment.md) | Verified V2 range (2.1.2 through 2.2.7), native adapter contracts, session/history differences, permission guard and verification limits |
| [Provider sessions](architecture/provider-sessions.md) | Native identities, recovery and compaction details |
| [Native child sessions](native-child-sessions.md) | How each provider stores sub-agent sessions, what links a child to its parent and how import uses it |
| [Asynchronous send durability](asynchronous-send-durability.md) | Current admission predicates, remaining publication work and retained ownership barriers |
| [Chat/workspace services](architecture/chats-imports-workspaces.md) | Imports, ownership, worktrees and deletion |
| [SVN through a Git mirror](svn-git-mirror-design.md) | Design, spike results and current state of the UAM-owned Git mirror of an SVN checkout (#521); implemented and awaiting acceptance, without SSH workspaces or publishing a chat's branch as a new SVN branch |
| [SVN branch merge](svn-merge-design.md) | Design for merging SVN branches in the commit panel (#520), approved by David 2026-12-13 |
| [VCS adapter protocol](vcs-adapter-protocol.md) | Version 1 of the JSON-RPC protocol for external version-control adapters, its conformance runner and sample (#522); used read-only by the commit panel in builds with the opt-in `UAM_ENABLE_VCS_ADAPTERS` flag |
| [Persistence](architecture/app-state-persistence.md) | Storage/cache relationships |
| [Data-folder transition](data-folder-transition.md) | Preference and stopped handoff/rollback implemented in source; live activation gated |
| [React/CEF](architecture/react-cef-transport.md) | Bridge and history transport |
| [Companion protocol](companion-protocol.md) | Restricted HTTP API for the native iPhone client |
| [Execution hosts](architecture/execution-hosts.md) | Helper and routing details |
| [Memory](architecture/durable-memory.md) | Recall/extraction policy and file delivery |
| [Permissions](architecture/permissions-notifications.md) | Native/UAM approval mapping and imports |
| [Usage](architecture/usage-history.md) | Collection and paged snapshots |
| [Build/release](architecture/build-test-release.md) | Incremental builds, tests and signing |
| [Central setup](central-configuration.md) | Resource delivery and launch constraints |
| [Computer use](computer-use.md) | Controller, trust boundaries and platform packaging |
| [Security](security-enterprise.md) | Existing security controls and deployment checks |
| [Settings history](settings-history.md) | Recorded layout choices and implementation notes |
| [Visual Studio](visual-studio-solution.md) | Platform-specific developer setup |
| [Duplication audit](codebase-dedup-report.md) | Prior code investigation, not product behaviour |
| [Performance suite](performance-suite.md) | Twelve user-facing metrics from timed tests and the packaged app, the synthetic fixture, CI report and baseline |
| [Archived performance script](history/run_performance_test.ps1) | Manual Windows 500-chat load fixture; still writes the removed `rag_enabled` field |

V5 acceptance and assigned owners are recorded in the [archived V5 change log](https://github.com/davidtaylor6130/Universal-Agent-Manager/blob/1d4865fcb/V5%20Improvement%20Change%20log.md); new work is tracked in GitHub PRs and issues.

## Previous entry points

These short compatibility pages preserve existing repository links: [provider parity](../provider-runtime-parity.md), [central configuration](../central-configuration.md), [duplication audit](../codebase-dedup-report.md) and [Visual Studio](../visual-studio-solution.md).
