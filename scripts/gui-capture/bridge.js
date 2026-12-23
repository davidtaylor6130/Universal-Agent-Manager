// Runs in the page before the app: a stand-in for the native bridge that answers from the made-up data.
(() => {
  const fixture = window.__uamFixture
  const DAY = 86400000
  const totals = (scale) => { const input = Math.round(42000 * scale), cached = Math.round(310000 * scale), write = Math.round(26000 * scale), output = Math.round(18000 * scale), total = input + cached + write + output; return { inputTokens: input, cachedInputTokens: cached, cacheWriteTokens: write, outputTokens: output, reasoningTokens: Math.round(output / 3), totalTokens: total, reportedCostUsd: 0, estimatedCostUsd: Math.round(scale * 250) / 100, estimatedCacheSavingsUsd: Math.round(scale * 90) / 100, reportedCostTokens: 0, estimatedCostTokens: total, unpricedTokens: 0, records: Math.max(1, Math.round(12 * scale)), sessions: 1 } }
  const sum = (rows) => rows.reduce((all, r) => { for (const k of Object.keys(totals(1))) all[k] = (all[k] ?? 0) + r[k]; return all }, Object.fromEntries(Object.keys(totals(1)).map((k) => [k, 0])))
  function usage(p) {
    const days = p.windowDays ?? p.days ?? 7, now = Date.now()
    const start = days === 0 ? 0 : days === 1 ? now - DAY : Math.floor(now / DAY) * DAY - (days - 1) * DAY
    const chartStart = days === 0 ? (Math.floor(now / DAY) - 29) * DAY : start
    const share = { 'codex-cli': 1.4, 'claude-cli': 1, 'gemini-cli': 0.4 }
    const ids = ['codex-cli', 'claude-cli', 'gemini-cli', 'opencode-cli', 'copilot-cli', 'antigravity-cli'].concat(fixture.customAcp ? ['custom-acp'] : [])
    const bucketStarts = []; for (let t = Math.floor(chartStart / DAY) * DAY; t <= now; t += DAY) bucketStarts.push(t)
    const empty = fixture.usageEmpty
    const providerDays = empty ? [] : bucketStarts.flatMap((startMs, i) => Object.entries(share).map(([providerId, s]) => ({ ...totals(s * (1 + Math.abs(Math.sin(i * 1.7)))), providerId, startMs })))
    const daysRows = empty ? [] : bucketStarts.map((startMs) => ({ ...sum(providerDays.filter((r) => r.startMs === startMs)), startMs }))
    const providerHours = [], hours = []
    if (days === 1 && !empty) for (let h = Math.floor(start / 3600000); h <= now / 3600000; h += 3) { const startMs = h * 3600000; const rows = Object.entries(share).map(([providerId, s]) => ({ ...totals(s * 0.3), providerId, startMs })); providerHours.push(...rows); hours.push({ ...sum(rows), startMs }) }
    const base = days === 1 && !empty ? providerHours : providerDays
    const providers = ids.map((providerId) => ({ ...sum(base.filter((r) => r.providerId === providerId)), providerId, available: Boolean(share[providerId]), files: 3, errors: 0, invalidLines: 0, oversizedLines: 0, suppressedForkRecords: 0, pendingLines: 0 }))
    const names = { 'codex-cli': 'gpt-large', 'claude-cli': 'opus', 'gemini-cli': 'gemini-pro' }
    return { version: 3, asOfMs: now, windowDays: days, collecting: false, collectionError: '', executionHostId: p.executionHostId ?? 'local', source: 'native-transcripts', startMs: start, endMs: now, totals: sum(providers), complete: true, filesChecked: 9, filesTotal: 9, bytesRead: 90000, duplicates: 0, unidentifiedRecords: 0, listingLimited: false,
      ...(days === 0 ? { chartStartMs: chartStart, chartBucketMs: DAY, historyCoverage: { kind: 'recorded-and-available-history', previouslyPrunedReceiptsMayBeMissing: false } } : {}),
      providers, models: empty ? [] : providers.filter((r) => r.totalTokens).map((r) => { const { available, files, errors, invalidLines, oversizedLines, suppressedForkRecords, pendingLines, ...rest } = r; return { ...rest, modelId: names[r.providerId], speed: 'standard' } }), days: daysRows, hours, providerDays, providerHours }
  }
  function reply(action, payload) {
    if (action in fixture.replies && fixture.overrides.includes(action)) return fixture.replies[action]
    if (action === 'getInitialState') return fixture.state
    if (action === 'getUsageHistory') return usage(payload)
    if (action === 'getChatMessages') {
      const chat = fixture.state.chats.find((c) => c.id === payload.chatId)
      const messages = fixture.messages[payload.chatId] ?? (chat ? fixture.shortConversation : [])
      return { chatId: payload.chatId, messagesDigest: 'd-' + payload.chatId, messages, startIndex: 0, totalCount: messages.length, userMessageIndices: messages.flatMap((m, i) => m.role === 'user' ? [i] : []) }
    }
    if (action === 'listManagedSubagents') return payload.chatId === fixture.subagentChat ? fixture.replies[action] : { chatId: payload.chatId, controlScopeId: 'scope', runs: [], offset: payload.offset ?? 0, nextOffset: null, totalCount: 0 }
    if (action === 'getProviderAllowances') return { ...fixture.replies[action], executionHostId: payload.executionHostId }
    if (action === 'getProviderMcpStatus') return { ...fixture.replies[action], executionHostId: payload.executionHostId ?? 'local' }
    return fixture.replies[action]
  }
  window.__uamUnanswered = {}
  window.__uamRequests = []
  window.cefQuery = ({ request, onSuccess, onFailure }) => {
    const { action, payload = {} } = JSON.parse(request)
    const op = payload?.operation ? `${action}:${payload.operation}` : action
    window.__uamRequests.push(op)
    const value = reply(action, payload)
    setTimeout(() => {
      if (value === undefined) { window.__uamUnanswered[op] = (window.__uamUnanswered[op] ?? 0) + 1; onSuccess('{}'); return }
      if (value?.__hang) return
      if (value?.__error) { onFailure(value.code ?? 500, value.__error); return }
      onSuccess(JSON.stringify(value))
    }, 5)
  }
  for (const [key, value] of Object.entries(fixture.storage)) localStorage.setItem(key, value)
  // Outside services are never reached: the update check reads its made-up catalogue from storage.
  window.fetch = async (url, ...rest) => { throw new TypeError(`Blocked in pictures: ${url}`) }
  Object.defineProperty(navigator, 'platform', { value: 'MacIntel' })
})()
