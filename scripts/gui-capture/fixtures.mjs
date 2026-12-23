// Made-up data for the GUI pictures. Nothing here describes a real person, project or computer.
export const NOW = Date.parse('2026-12-15T14:30:00Z')
const ago = (minutes) => new Date(NOW - minutes * 60000).toISOString()
const ID = { codex: 'codex-cli', claude: 'claude-cli', gemini: 'gemini-cli', opencode: 'opencode-cli', copilot: 'copilot-cli', antigravity: 'antigravity-cli', acp: 'custom-acp' }
export const PROVIDER = ID

const provider = (id, name, shortName, extra = {}) => ({ id, name, shortName, outputMode: 'structured', supportsCli: true, supportsStructured: true, structuredProtocol: 'acp', structuredPermissionControl: 'uam', terminalPermissionControl: 'provider', supportsNativeSteering: true, ...extra })
const providers = [
  provider(ID.codex, 'Codex CLI', 'Codex', { structuredProtocol: 'codex-app-server', npmPackageName: '@openai/codex' }),
  provider(ID.claude, 'Claude Code', 'Claude', { structuredProtocol: 'claude-code-stream-json', npmPackageName: '@anthropic-ai/claude-code' }),
  provider(ID.gemini, 'Gemini CLI', 'Gemini', { structuredProtocol: 'gemini-acp', npmPackageName: '@google/gemini-cli' }),
  provider(ID.opencode, 'OpenCode', 'OpenCode', { structuredProtocol: 'opencode-acp', npmPackageName: 'opencode-ai' }),
  provider(ID.copilot, 'GitHub Copilot CLI', 'Copilot', { structuredProtocol: 'copilot-acp', npmPackageName: '@github/copilot' }),
  provider(ID.antigravity, 'Antigravity', 'Antigravity', { structuredProtocol: 'antigravity' }),
]

const model = (id, name, description, contextWindowTokens, maxOutputTokens, more = {}) => ({ id, name, description, contextWindowTokens, maxOutputTokens, defaultReasoningEffort: 'medium', supportedReasoningEfforts: ['low', 'medium', 'high'], ...more })
export const models = {
  [ID.codex]: [model('gpt-large', 'GPT Large', 'Best for long coding tasks', 400000, 128000), model('gpt-small', 'GPT Small', 'Fast everyday edits', 200000, 64000), model('gpt-mini', 'GPT Mini', 'Lowest cost', 128000, 16000)],
  [ID.claude]: [model('opus', 'Opus', 'Complex work and planning', 200000, 64000), model('sonnet', 'Sonnet', 'Balanced speed and quality', 200000, 64000), model('haiku', 'Haiku', 'Quick answers', 200000, 32000)],
  [ID.gemini]: [model('gemini-pro', 'Gemini Pro', 'Large context reasoning', 1000000, 65000), model('gemini-flash', 'Gemini Flash', 'Fast responses', 1000000, 65000)],
  [ID.opencode]: [model('local/coder', 'Coder', 'Self-hosted model', 131072, 8192)],
  [ID.copilot]: [model('auto', 'Auto', 'Picks a model for each request', 128000, 16000)],
  [ID.antigravity]: [model('default', 'Default', 'Provider default', null, null)],
}

const LOCAL = 'local'
const SSH = 'build-box'
const SSH2 = 'win-lab'
const folders = [
  { id: 'f-shop', title: 'corner-shop', directory: '/Users/sam/code/corner-shop', collapsed: false, executionHostId: LOCAL },
  { id: 'f-weather', title: 'weather-station', directory: '/Users/sam/code/weather-station', collapsed: false, executionHostId: LOCAL, customIcon: { type: 'text', value: 'lucide:cloud-sun' } },
  { id: 'f-remote', title: 'render-farm', directory: '/srv/projects/render-farm', collapsed: false, executionHostId: SSH },
  { id: 'f-legacy', title: 'ledger-svn', directory: '/Users/sam/code/ledger', collapsed: true, executionHostId: LOCAL },
]

const text = (t) => ({ type: 'assistant_text', text: t })
const tool = (id) => ({ type: 'tool_call', toolCallId: id })
export const conversation = [
  { role: 'user', content: 'The basket total is wrong when a discount code is applied twice. Can you find out why and fix it?', createdAt: ago(1500), attachments: [{ id: 'a1', name: 'basket.log', type: 'text/plain', kind: 'file', size: 18432, path: '/Users/sam/code/corner-shop/logs/basket.log', mimeType: 'text/plain' }], inputWriteCompleted: true },
  { role: 'assistant', providerId: ID.codex, modelId: 'gpt-large', createdAt: ago(1496), processingTimeMs: 134000,
    content: 'The discount was stored as a list, so a second click added the same code again.\n\n### What changed\n\n- `applyDiscount` ignores a code that is already on the basket.\n- The total is worked out from unique codes only.\n\n```ts\nexport function applyDiscount(basket: Basket, code: string): Basket {\n  if (basket.codes.includes(code)) return basket\n  return { ...basket, codes: [...basket.codes, code] }\n}\n```\n\n| Case | Before | After |\n| --- | --- | --- |\n| One code | 18.00 | 18.00 |\n| Same code twice | 16.20 | 18.00 |\n\n> The checkout page keeps its old behaviour for different codes.\n\nSee `src/basket/discount.ts` and `src/basket/total.ts`.',
    thoughts: 'The log shows the same code twice. I should look at how codes are stored.',
    toolCalls: [
      { id: 't1', title: 'Read src/basket/discount.ts', kind: 'read', status: 'completed', content: 'export function applyDiscount(basket, code) {\n  basket.codes.push(code)\n}' },
      { id: 't2', title: 'npm test -- basket', kind: 'execute', status: 'completed', content: '✓ basket total (12)\n✓ discount codes (7)\n\nTests 19 passed' },
      { id: 't3', title: 'Edit src/basket/discount.ts', kind: 'edit', status: 'completed', content: '--- a/src/basket/discount.ts\n+++ b/src/basket/discount.ts\n@@ -1,3 +1,4 @@\n-  basket.codes.push(code)\n+  if (basket.codes.includes(code)) return basket\n+  return { ...basket, codes: [...basket.codes, code] }\n' },
      { id: 't4', title: 'npm run lint', kind: 'execute', status: 'failed', content: 'error: unused import in src/basket/total.ts' },
    ],
    blocks: [{ type: 'thought', text: 'The log shows the same code twice. I should look at how codes are stored.' }, tool('t1'), tool('t2'), tool('t3'), tool('t4'),
      text('The discount was stored as a list, so a second click added the same code again.\n\n### What changed\n\n- `applyDiscount` ignores a code that is already on the basket.\n- The total is worked out from unique codes only.\n\n```ts\nexport function applyDiscount(basket: Basket, code: string): Basket {\n  if (basket.codes.includes(code)) return basket\n  return { ...basket, codes: [...basket.codes, code] }\n}\n```\n\n| Case | Before | After |\n| --- | --- | --- |\n| One code | 18.00 | 18.00 |\n| Same code twice | 16.20 | 18.00 |\n\n> The checkout page keeps its old behaviour for different codes.\n\nSee `src/basket/discount.ts` and `src/basket/total.ts`.')] },
  { role: 'user', content: 'Good. Please add a test for the double click as well.', createdAt: ago(42), inputWriteCompleted: true },
  { role: 'assistant', providerId: ID.codex, modelId: 'gpt-large', createdAt: ago(40), processingTimeMs: 48000, content: 'Added a test that applies the same code twice and checks that the total does not change.', toolCalls: [{ id: 't5', title: 'Edit tests/basket.test.ts', kind: 'edit', status: 'completed', content: '+ it("ignores a repeated code")' }], blocks: [tool('t5'), text('Added a test that applies the same code twice and checks that the total does not change.')] },
]

const acp = (providerId, extra = {}) => ({
  sessionId: 'native-' + providerId, providerId, protocolKind: 'acp', running: true, processing: false, lifecycleState: 'ready', readySinceLastSelect: false, lastError: '',
  availableModels: models[providerId], currentModelId: models[providerId][0].id, currentModeId: 'default',
  availableModes: [{ id: 'default', name: 'Default', description: 'Ask before changes' }, { id: 'plan', name: 'Plan', description: 'Plan only' }],
  availableCommands: [{ name: 'review', description: 'Review the current changes', inputHint: '' }, { name: 'compact', description: 'Shorten the conversation', inputHint: '' }],
  agentInfo: { name: providerId, title: providerId, version: '1.4.0' },
  providerUsage: { contextUsage: { updatedAt: NOW, usedTokens: 84000, windowTokens: 200000 }, tokenUsage: null, rateLimits: null },
  ...extra,
})
const chat = (id, title, folderId, providerId, minutes, extra = {}) => {
  const folder = folders.find((f) => f.id === folderId)
  return { id, title, folderId, providerId, executionHostId: folder?.executionHostId ?? LOCAL, workspaceDirectory: folder?.directory ?? '', modelId: models[providerId][0].id, approvalMode: 'default', commandSafetyTier: 'off', memoryEnabled: true, memoryLevel: 'strict', createdAt: ago(minutes + 60), updatedAt: ago(minutes), interactionAt: ago(minutes), lastOpenedAt: ago(minutes), messageCount: 4, messagesDigest: 'd-' + id, uamAgentId: 'build', uamControlEnabled: true, acpSession: acp(providerId), ...extra }
}
export const CHAT = { main: 'c-basket', busy: 'c-busy', ask: 'c-permission', question: 'c-question', fail: 'c-error', empty: 'c-empty', imported: 'c-imported', goal: 'c-goal', remote: 'c-remote', sub: 'c-sub', done: 'c-done', loading: 'c-loading', cli: 'c-cli', secret: 'c-secret', side: 'c-side', svn: 'c-svn', plan: 'c-plan', timeout: 'c-timeout', queue: 'c-queue', unsent: 'c-unsent', compact: 'c-compact', hold: 'c-hold', historyError: 'c-history-error', stopped: 'c-stopped', readerror: 'c-readerror' }

const runningTurn = [
  { role: 'user', content: 'Add a rain gauge chart to the station page.', createdAt: ago(3), inputWriteCompleted: true },
  { role: 'assistant', providerId: ID.claude, modelId: 'opus', createdAt: ago(2), content: 'I am reading the station page first.', toolCalls: [], blocks: [text('I am reading the station page first.')] },
]
const busyTools = [
  { id: 'b1', title: 'Read src/station/page.tsx', kind: 'read', status: 'completed', content: 'export function StationPage() {}' },
  { id: 'b2', title: 'npm run build', kind: 'execute', status: 'in_progress', content: 'vite building for production...' },
]
export function buildState() {
  const chats = [
    chat(CHAT.main, 'Fix double discount in basket', 'f-shop', ID.codex, 40, { pinned: true }),
    chat(CHAT.busy, 'Rain gauge chart', 'f-weather', ID.claude, 1, { acpSession: acp(ID.claude, { processing: true, lifecycleState: 'processing', toolCalls: busyTools, turnUserMessageIndex: 0, turnAssistantMessageIndex: 1, turnSerial: 1, turnEvents: [text('I am reading the station page first.'), tool('b1'), tool('b2')] }) }),
    chat(CHAT.ask, 'Update the payment library', 'f-shop', ID.codex, 4, { acpSession: acp(ID.codex, { processing: true, lifecycleState: 'waitingPermission', attentionKind: 'command', turnUserMessageIndex: 0, turnAssistantMessageIndex: 1, turnSerial: 1,
      toolCalls: [{ id: 'p1', title: 'npm install payments@4', kind: 'execute', status: 'pending', content: 'npm install payments@4' }], turnEvents: [text('The library needs a newer version.'), tool('p1'), { type: 'permission_request', requestId: 'r1', toolCallId: 'p1' }],
      pendingPermission: { requestId: 'r1', toolCallId: 'p1', title: 'Run npm install payments@4', kind: 'execute', status: 'pending', content: 'npm install payments@4', safetyRisk: 'warn', safetyTier: 'medium', options: [{ id: 'once', name: 'Allow once', kind: 'allow_once' }, { id: 'always', name: 'Always allow', kind: 'allow_always' }, { id: 'no', name: 'Reject', kind: 'reject_once' }] } }) }),
    chat(CHAT.question, 'Choose a map library', 'f-weather', ID.claude, 6, { acpSession: acp(ID.claude, { processing: true, lifecycleState: 'waitingUserInput', attentionKind: 'question', turnUserMessageIndex: 0, turnAssistantMessageIndex: 1, turnSerial: 1, turnEvents: [text('I need one decision first.'), { type: 'user_input_request', requestId: 'q1' }],
      pendingUserInput: { requestId: 'q1', itemId: 'q1', status: 'pending', attentionKind: 'question', questions: [{ id: 'lib', header: 'Map', question: 'Which map library should the station page use?', isOther: true, isSecret: false, options: [{ label: 'Leaflet', description: 'Small and well known. Raster tiles only.' }, { label: 'MapLibre', description: 'Vector tiles and smooth zoom. Larger download.' }, { label: 'No map', description: 'Show coordinates as text for now.' }] }, { id: 'layers', header: 'Layers', question: 'Which layers should be on at first?', isOther: false, isMultiple: true, isSecret: false, options: [{ label: 'Rain', description: 'Last hour' }, { label: 'Wind', description: 'Live arrows' }] }] } }) }),
    chat(CHAT.fail, 'Nightly import job', 'f-shop', ID.gemini, 90, { acpSession: acp(ID.gemini, { lifecycleState: 'error', running: false, attentionKind: 'error', lastError: 'The provider stopped before it finished the reply.', lastExitCode: 1, recentStderr: 'Error: connect ETIMEDOUT 203.0.113.9:443\n    at TCPConnectWrap.afterConnect', diagnostics: [{ time: ago(90), event: 'process_exit', reason: 'exit', method: 'prompt', requestId: '4', code: 1, message: 'Process ended with code 1', detail: 'connect ETIMEDOUT', lifecycleState: 'error' }] }) }),
    chat(CHAT.empty, 'New chat', 'f-shop', ID.codex, 0, { messageCount: 0 }),
    chat(CHAT.imported, 'Imported: price list parser', 'f-shop', ID.gemini, 4000, { importedReadOnly: true, acpSession: undefined }),
    chat(CHAT.goal, 'Move tests to the new runner', 'f-weather', ID.codex, 12, { goalMode: true, activeGoalId: 'g1', goals: [{ id: 'g1', objective: 'Move every unit test to the new runner and keep the suite green', status: 'active', tokenBudget: 500000, tokensUsed: 182000, completedItems: ['Convert parser tests', 'Convert chart tests'], remainingItems: ['Convert upload tests', 'Remove the old runner'], currentStep: 'Convert upload tests', lastVerification: '142 of 180 tests pass on the new runner.', loopCount: 3, createdAt: ago(200), updatedAt: ago(12), executionOwner: 'uam' }] }),
    chat(CHAT.remote, 'Speed up tile rendering', 'f-remote', ID.claude, 25, {}),
    chat(CHAT.sub, 'Review the upload service', 'f-weather', ID.claude, 18, {}),
    chat(CHAT.done, 'Translate the help page', 'f-shop', ID.opencode, 300, { settledAt: ago(280), acpSession: undefined }),
    chat(CHAT.loading, 'Old release notes', 'f-weather', ID.gemini, 9000, { acpSession: undefined }),
    chat(CHAT.cli, 'Terminal: database backup', 'f-shop', ID.codex, 70, { cliTerminal: { terminalId: 'term-1', startupTime: 1, frontendChatId: 'c-cli', sourceChatId: 'c-cli', running: true, lifecycleState: 'idle', turnState: 'idle', lastError: '' } }),
    chat(CHAT.secret, 'Connect the mail service', 'f-shop', ID.codex, 8, { acpSession: acp(ID.codex, { processing: true, lifecycleState: 'waitingUserInput', attentionKind: 'question', turnEvents: [{ type: 'user_input_request', requestId: 'uam-control:s1' }], turnUserMessageIndex: 0, turnAssistantMessageIndex: 1, turnSerial: 1, pendingUserInput: { requestId: 'uam-control:s1', itemId: 'uam-control:s1', status: 'pending', attentionKind: 'question', questions: [{ id: 'secret', header: 'Secret', question: 'Mail service API key', isOther: false, isSecret: true, options: [] }], secretRequest: { label: 'Mail service API key', reason: 'Needed to send one test message.', placeholder: 'Paste the key', url: 'https://mail.example.com/keys', provider: 'Codex', host: null, localPlatform: 'macos', planOptIn: false, keychain: { available: true, saved: false } } } }) }),
    chat(CHAT.svn, 'Ledger rounding fix', 'f-legacy', ID.copilot, 150, {}),
    chat(CHAT.plan, 'Plan the login page', 'f-shop', ID.codex, 14, { approvalMode: 'plan', acpSession: acp(ID.codex, { currentModeId: 'plan', planSummary: 'Build the login page in three steps.', planEntries: [{ content: 'Add the form', priority: 'high', status: 'completed' }, { content: 'Connect the session API', priority: 'high', status: 'in_progress' }, { content: 'Write tests', priority: 'medium', status: 'pending' }] }) }),
    chat(CHAT.timeout, 'Compress the image set', 'f-weather', ID.codex, 33, { acpSession: acp(ID.codex, { lifecycleState: 'error', running: false, attentionKind: 'error', lastError: 'Turn timed out after 10 minutes without activity.', timeoutStop: { label: 'Turn inactivity', seconds: 600 } }) }),
    chat(CHAT.queue, 'Rename the export menu', 'f-shop', ID.claude, 2, { acpSession: acp(ID.claude, { processing: true, lifecycleState: 'processing', turnUserMessageIndex: 0, turnAssistantMessageIndex: 1, turnSerial: 1, turnEvents: [text('Renaming the menu now.')], queuedPrompts: [{ id: 'q-1', revision: 1, text: 'Then update the screenshots in the help page.', uamAgentId: 'build', markdownStoreFiles: [], attachments: [], goalMode: false, goalId: '' }, { id: 'q-2', revision: 1, text: 'Run the full test suite when you are done.', uamAgentId: 'build', markdownStoreFiles: [], attachments: [], goalMode: false, goalId: '' }] }) }),
    chat(CHAT.compact, 'Long refactor', 'f-weather', ID.claude, 5, { acpSession: acp(ID.claude, { compacting: true, processing: true, lifecycleState: 'processing' }) }),
    chat(CHAT.hold, 'Automation: weekly report', 'f-shop', ID.codex, 16, { messageCount: 0, automationTokenName: 'Weekly report', automationGitPermission: 'commit', automationMaxIterations: 5, automationPendingPrompt: 'Collect the sales figures for last week and write a one page summary in docs/reports.' }),
    chat(CHAT.readerror, 'Archived migration notes', 'f-weather', ID.gemini, 12000, { acpSession: undefined }),
    chat(CHAT.side, 'Side question about dates', 'f-shop', ID.codex, 38, { temporaryParentChatId: CHAT.main }),
  ]
  const version = (providerId, installed, latest, extra = {}) => ({ providerId, installedVersion: installed, selectedVersion: installed, availableVersions: [{ version: installed, preferred: false }, { version: latest, preferred: true }], preferredVersion: 'latest', verifiedVersion: installed, verifiedAt: ago(3000), status: installed === latest ? 'verified' : 'untested', message: installed === latest ? 'Up to date.' : 'A newer version is available.', running: false, installMethod: 'npm', lastInstallStatus: 'none', lastCommand: '', lastOutput: '', canInstall: true, ...extra })
  return {
    stateRevision: 1, bootId: 'boot-1', appVersion: '5.3.1', runnerProtocolVersion: 12,
    folders, chats, selectedChatId: CHAT.main, providers,
    resourceCollections: [
      { id: 'col-1', name: 'Client work', collapsed: false, references: [{ id: 'r1', type: 'workspace-folder', target: 'f-shop', label: 'corner-shop' }, { id: 'r2', type: 'website', target: 'https://example.com/board', label: 'Task board' }, { id: 'r3', type: 'file', target: '/Users/sam/notes/shop.md', label: 'shop.md' }] },
      { id: 'col-2', name: 'Hobby', collapsed: false, references: [] },
    ],
    providerModelCatalogs: Object.entries(models).map(([providerId, availableModels]) => ({ providerId, workspaceDirectory: '', executionHostId: 'local', availableModels, currentModelId: availableModels[0].id, modelsLoading: false, modelRefreshError: '' })),
    startupNativeImports: { phase: 'idle', generation: '', totalCount: 0, importedCount: 0 },
    settings: {
      activeProviderId: ID.codex, defaultNewChatProviderId: ID.codex, theme: 'focus', branchSwitching: true, branchSwitchSystems: ['git', 'svn'], hostScopedSettings: true, hostScopedSettingsValues: {},
      memoryEnabledDefault: true, memoryLevelDefault: 'strict', memoryIdleDelaySeconds: 60, memoryRecallBudgetBytes: 4096, goalMaxLoopIterations: 20, goalTokenBudget: 0,
      gitEnabled: true, svnEnabled: true, gitAutoWorktree: false, gitSnapshotSvn: false, gitSnapshotPlainFolders: false, gitDefaultBaseBranch: 'main', gitPullBeforeChat: true, svnUpdateBeforeChat: false, svnRepositoryLayouts: [{ repository: 'https://svn.example.com/ledger', trunk: 'trunk', branches: 'branches', tags: 'tags' }], svnGitMirrorWorkspaces: [], gitPortMethod: 'patch', worktreeCleanupEnabled: true, worktreeRetentionDays: 14, backupLogRetentionDays: 30, httpCacheClearIntervalDays: 7,
      updateChecksEnabled: true, automaticProviderUpdates: false, updateLastCheckedAt: ago(30), dismissedUpdateVersions: {}, memoryLastStatus: 'Saved 2 memories.',
      memoryWorkerBindings: { [ID.codex]: { workerProviderId: ID.codex, workerModelId: 'gpt-mini' } },
      permissionCommandRules: [{ id: 'rule-1', tool: 'command', providerId: '', workspace: '', pattern: 'git push *', action: 'ask', enabled: true }, { id: 'rule-2', tool: 'command', providerId: '', workspace: '', pattern: 'rm -rf *', action: 'deny', enabled: true }], permissionAiReviewEnabled: true,
      providerChatDefaults: {}, markdownStoreDirectory: '/Users/sam/.uam/skills', defaultEditorPresetId: 'vscode',
      centralProviderConfiguration: { enabled: true, instructions: 'Use plain English.\nKeep commits small.', instructionFiles: ['/Users/sam/notes/AGENTS.md'], skillDirectories: ['/Users/sam/.uam/skills'], defaultSkills: [], defaultAgentId: 'build', uamControlEnabled: true },
      mcpServers: [{ id: 'm1', name: 'Docs search', workspaceDirectory: '', executionHostId: '', transport: 'http', command: '', args: [], url: 'https://mcp.example.com/docs', environment: [], headers: [], enabled: true }, { id: 'm2', name: 'Database', workspaceDirectory: '', executionHostId: '', transport: 'stdio', command: 'db-mcp', args: ['--read-only'], url: '', environment: [], headers: [], enabled: false }],
      executionHosts: [
        { id: LOCAL, label: 'This computer', transport: 'local' },
        { id: SSH, label: 'Build box', transport: 'ssh', sshAlias: 'build-box', runnerStatus: 'ready', runnerVersion: '5.3.1', runnerProtocolVersion: 12, platform: 'linux', architecture: 'x64', lastSeenAt: ago(2), startupEnabled: true, runnerStartupApplied: 'enabled' },
        { id: SSH2, label: 'Windows lab', transport: 'ssh', sshAlias: 'win-lab', runnerStatus: 'offline', runnerVersion: '5.2.3', runnerProtocolVersion: 11, platform: 'windows', architecture: 'x64', lastSeenAt: ago(3000) },
      ],
      executionRouting: { enabled: true, repositoryMatching: true, hosts: [{ hostId: SSH, enabled: true, maxActiveTurns: 4, providers: [{ providerId: ID.claude, connectionIdentity: 'ci', providerConfigurationIdentity: 'pi' }], workspaceMappings: [] }] },
      computePools: [{ id: 'pool-1', name: 'Shared GPU', limit: 2, members: [{ providerId: ID.opencode, modelId: 'local/coder' }] }],
      hostAdmission: { localSlotLimit: 0, remoteSlotLimit: 8, backgroundBudget: 2, softCpuPercent: 85, softFreeMemoryPercent: 10, hardCpuPercent: 95, hardCpuSeconds: 30, hardFreeMemoryPercent: 5 },
      favoriteUamAgentIds: ['reviewer'], uamAgentCycleShortcut: 'shift+tab', computerUseGloballyEnabled: true, computerUseRevocationPending: false, computerUseAllowlistEnabled: true, computerUseAllowedApplications: [{ identityKind: 'bundleId', identity: 'com.example.notes' }],
      voiceInputMode: 'system', voiceInputCapabilities: { system: { supported: true, reason: '' }, local: { supported: false, reason: 'No local model is installed.' }, server: { supported: true, reason: '' } },
      nativeImportExcludedTitlePrefixes: ['scratch:'], nativeImportExcludedDirectories: ['/Users/sam/tmp'], nativeImportStartupMaxAgeDays: 30, showProviderIconsInSidebar: true, showWorktreePathInSidebar: true,
    },
    memoryActivity: { entryCount: 12, lastCreatedAt: ago(20), lastCreatedCount: 2, runningCount: 0, lastStatus: 'Saved 2 memories.', lastWorkerChatId: CHAT.main, lastWorkerProviderId: ID.codex, lastWorkerUpdatedAt: ago(20), lastWorkerStatus: 'Completed', lastWorkerOutput: 'Saved 2 memories.' },
    cliVersionManager: {
      providers: [version(ID.codex, '1.4.0', '1.5.0'), version(ID.claude, '2.1.0', '2.1.0'), version(ID.gemini, '0.9.0', '0.9.0'), version(ID.opencode, '1.0.2', '1.0.2'), version(ID.copilot, '', '1.2.0', { status: 'unavailable', message: 'Not installed.', installMethod: 'unknown' }), version(ID.antigravity, '0.3.0', '0.3.0', { status: 'provider-managed', message: 'Updates itself.' })],
      remoteProviders: [version(ID.claude, '2.0.0', '2.1.0', { executionHostId: SSH, executionHostName: 'Build box' })],
    },
    shellActions: [{ id: 'sa-1', label: 'Summarise folder', skillPath: 'summary.md', providerId: ID.codex, modelId: '', groupPath: ['Universal Agent Manager'], acceptsFiles: false, acceptsFolders: true, enabled: true, openWorkspace: true }],
    computePoolUsage: { 'pool-1': { inUse: 1, waiting: 0 } },
    hostAdmissionUsage: { local: { label: 'This computer', interactive: 2, agent: 1, background: 0, waiting: 0, slotLimit: 8, backgroundBudget: 2, health: 'ready' }, [SSH]: { label: 'Build box', interactive: 1, agent: 0, background: 1, waiting: 0, slotLimit: 8, backgroundBudget: 2, health: 'ready' } },
    executionHostLoad: { hosts: { local: { status: 'known', cores: 10, loadAverage1m: 2.4, cpuPercent: null, memoryAvailableBytes: 8e9, memoryTotalBytes: 32e9, processes: 3, inUse: 3, waiting: 0, limit: null }, [SSH]: { status: 'known', cores: 32, loadAverage1m: 6.1, cpuPercent: null, memoryAvailableBytes: 40e9, memoryTotalBytes: 128e9, processes: 1, inUse: 1, waiting: 0, limit: 4 } }, unassignedWaiting: 0 },
    prWatches: [], timers: { notices: [] }, shellActionNotification: '', statusLine: '', pendingDeletion: null,
  }
}
export const messagesFor = {
  [CHAT.main]: conversation,
  [CHAT.busy]: [{ ...runningTurn[0] }, { ...runningTurn[1], toolCalls: busyTools, blocks: [text('I am reading the station page first.'), tool('b1'), tool('b2')] }],
  [CHAT.empty]: [], [CHAT.hold]: [],
  [CHAT.ask]: [{ role: 'user', content: 'Update the payment library to the current major version.', createdAt: ago(5), inputWriteCompleted: true }, { role: 'assistant', providerId: ID.codex, createdAt: ago(4), content: 'The library needs a newer version.', toolCalls: [{ id: 'p1', title: 'npm install payments@4', kind: 'execute', status: 'pending', content: 'npm install payments@4' }], blocks: [text('The library needs a newer version.'), tool('p1')] }],
  [CHAT.question]: [{ role: 'user', content: 'Show the station on a map.', createdAt: ago(7), inputWriteCompleted: true }, { role: 'assistant', providerId: ID.claude, createdAt: ago(6), content: 'I need one decision first.', blocks: [text('I need one decision first.')] }],
  [CHAT.queue]: [{ role: 'user', content: 'Rename the export menu to Share.', createdAt: ago(3), inputWriteCompleted: true }, { role: 'assistant', providerId: ID.claude, createdAt: ago(2), content: 'Renaming the menu now.', blocks: [text('Renaming the menu now.')] }],
  [CHAT.sub]: [{ role: 'user', content: 'Review the upload service with two helpers.', createdAt: ago(20), inputWriteCompleted: true }, { role: 'assistant', providerId: ID.claude, modelId: 'opus', createdAt: ago(18), processingTimeMs: 90000, content: 'Both reviews are finished. The retry loop can run forever when the server returns 503.',
    toolCalls: [{ id: 'sa1', title: 'Check the retry logic', kind: 'agent', status: 'completed', isSubAgent: true, subAgentId: 'child-1', subAgentTitle: 'Check the retry logic', content: 'The loop has no upper limit.', subAgentResultContent: 'The loop has no upper limit.' }, { id: 'sa2', title: 'Check the file size limit', kind: 'agent', status: 'completed', isSubAgent: true, subAgentId: 'child-2', subAgentTitle: 'Check the file size limit', content: 'Files over 2 GB are refused.', subAgentResultContent: 'Files over 2 GB are refused.' }],
    blocks: [tool('sa1'), tool('sa2'), text('Both reviews are finished. The retry loop can run forever when the server returns 503.')] }],
}
export const shortConversation = [{ role: 'user', content: 'Please have a look at this.', createdAt: ago(100), inputWriteCompleted: true }, { role: 'assistant', providerId: ID.codex, createdAt: ago(99), processingTimeMs: 6000, content: 'Done. The change is small and the tests pass.', blocks: [text('Done. The change is small and the tests pass.')] }]
