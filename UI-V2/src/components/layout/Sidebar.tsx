import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import { Plus } from 'lucide-react'
import { FolderTree } from '../sidebar/FolderTree'
import { listedSessions } from '../../utils/listedSessions'
import { SidebarDeletionProgress } from '../sidebar/DeletionProgress'
import { ChatSearchBar } from '../sidebar/ChatSearchBar'
import { Button, Notice, RowButton } from '../ui'
import { useAppStore } from '../../store/useAppStore'
import { createRequestId, sendToCEF } from '../../ipc/cefBridge'
import type { ChatSearchFilters, ChatStatusFilterId } from '../sidebar/chatSearch'
import { DEFAULT_PROVIDER_ID, providerEnabledOnAny } from '../../utils/providerMetadata'
import './SidebarGlide.css'
import { shortcutLabel } from '../../utils/shortcuts'
import { loadNewChatPanel, warmPanelOn } from './panelModules'
import type { ChatSearchHit, SearchChatMessagesResponse } from '../../types/chatSearch'
import { sanitizeChatSearchHits } from '../../utils/chatSearchResults'

export function Sidebar() {
  const [searchQuery, setSearchQuery] = useState('')
  const [deepSearch, setDeepSearch] = useState(false)
  const [deepSearchSessionIds, setDeepSearchSessionIds] = useState<string[] | undefined>(undefined)
  const [deepSearchError, setDeepSearchError] = useState('')
  const [deepSearchHits, setDeepSearchHits] = useState<ChatSearchHit[]>([])
  const [hitRequestId, setHitRequestId] = useState('')
  const [deepSearchLoading, setDeepSearchLoading] = useState(false)
  const [deepSearchRetry, setDeepSearchRetry] = useState(0)
  const [filters, setFilters] = useState<ChatSearchFilters>({ providerIds: [], statusIds: [] })
  const latestDeepSearchRequestRef = useRef('')
  const setNewChatModalOpen = useAppStore((s) => s.setNewChatModalOpen)
  const sessions = useAppStore((s) => listedSessions(s.sessions))
  const bootstrapPending = useAppStore((s) => s.bootstrapPending)
  const providers = useAppStore((s) => s.providers)
  const providerAvailability = useAppStore((s) => s.providerAvailability)
  const executionHosts = useAppStore((s) => s.executionHosts)
  const jumpToChatSearchHit = useAppStore((s) => s.jumpToChatSearchHit)
  const clearChatSearchNavigation = useAppStore((s) => s.clearChatSearchNavigation)
  const searchNavigation = useAppStore((s) => s.chatSearchNavigation)
  const clearSearch = useCallback(() => setSearchQuery(''), [])
  const providerOptions = useMemo(() => {
    // The sidebar lists chats from every computer, so a provider turned off on all of them stays filterable only while chats still use it.
    const labels = new Map(providers.filter((provider) => providerEnabledOnAny(providerAvailability, provider.id, executionHosts) || sessions.some((session) => (session.providerId || DEFAULT_PROVIDER_ID) === provider.id))
      .map((provider) => [provider.id, provider.shortName || provider.name || provider.id]))
    for (const session of sessions) {
      const providerId = session.providerId || DEFAULT_PROVIDER_ID
      if (!labels.has(providerId)) {
        labels.set(providerId, providerId)
      }
    }
    return Array.from(labels.entries())
      .map(([id, label]) => ({ id, label }))
      .sort((a, b) => a.label.localeCompare(b.label))
  }, [providers, providerAvailability, executionHosts, sessions])
  const toggleProviderFilter = useCallback((providerId: string) => {
    setFilters((current) => ({
      ...current,
      providerIds: current.providerIds.includes(providerId)
        ? current.providerIds.filter((id) => id !== providerId)
        : [...current.providerIds, providerId],
    }))
  }, [])
  const toggleStatusFilter = useCallback((statusId: ChatStatusFilterId) => {
    setFilters((current) => ({
      ...current,
      statusIds: current.statusIds.includes(statusId)
        ? current.statusIds.filter((id) => id !== statusId)
        : [...current.statusIds, statusId],
    }))
  }, [])
  const clearFilters = useCallback(() => setFilters({ providerIds: [], statusIds: [] }), [])

  useEffect(() => {
    const previousRequestId = latestDeepSearchRequestRef.current
    if (previousRequestId) void clearChatSearchNavigation(previousRequestId)
    latestDeepSearchRequestRef.current = ''
    setDeepSearchHits([])
    setHitRequestId('')
    const query = searchQuery.trim()
    if (!deepSearch || !query) {
      setDeepSearchSessionIds(undefined)
      setDeepSearchError('')
      setDeepSearchLoading(false)
      return
    }

    let cancelled = false
    setDeepSearchError('')
    setDeepSearchLoading(true)
    setDeepSearchSessionIds(undefined)
    const requestId = createRequestId('searchChatMessages')
    latestDeepSearchRequestRef.current = requestId
    const timer = window.setTimeout(() => {
      void sendToCEF<SearchChatMessagesResponse>({
        action: 'searchChatMessages',
        payload: { query, requestId },
        requestId,
      }).then((response) => {
        if (cancelled || latestDeepSearchRequestRef.current !== response.requestId) return
        setDeepSearchLoading(false)
        if (!response.ok || !Array.isArray(response.data?.chatIds)) {
          setDeepSearchError(response.error || 'Message search failed. Try again.')
          return
        }
        setDeepSearchSessionIds(response.data.chatIds)
        setDeepSearchHits(sanitizeChatSearchHits(response.data.hits, new Set(response.data.chatIds)))
        setHitRequestId(requestId)
      })
    }, 180)

    return () => {
      cancelled = true
      window.clearTimeout(timer)
    }
  }, [clearChatSearchNavigation, deepSearch, deepSearchRetry, searchQuery])

  return (
    <div className="uam-sidebar-glide flex flex-col h-full overflow-hidden" style={{ background: 'var(--sidebar-bg)' }}>
      <ChatSearchBar
        value={searchQuery}
        deepSearch={deepSearch}
        filters={filters}
        providerOptions={providerOptions}
        onChange={setSearchQuery}
        onClear={clearSearch}
        onToggleDeepSearch={() => setDeepSearch((enabled) => !enabled)}
        onToggleProviderFilter={toggleProviderFilter}
        onToggleStatusFilter={toggleStatusFilter}
        onClearFilters={clearFilters}
      />
      {deepSearchLoading && <div role="status" className="uam-sb-search-status px-3 pb-2 text-xs">Searching message contents…</div>}
      {deepSearchError && (
        <Notice tone="error" title="Message search failed" dismissible={false} dismissLabel="Dismiss" actions={<Button size="sm" variant="ghost" onClick={() => setDeepSearchRetry((value) => value + 1)}>Retry</Button>}>
          {deepSearchError}
        </Notice>
      )}
      {deepSearchHits.length > 0 && <div role="group" aria-label="Message matches" className="uam-sb-hits max-h-40 overflow-y-auto px-3 pb-2">
        <div className="uam-label uam-sb-hits__label">Message matches</div>
        {deepSearchHits.filter((hit) => sessions.some((session) => session.id === hit.chatId)).map((hit) => {
          const session = sessions.find((candidate) => candidate.id === hit.chatId)!
          const source = hit.field === 'thoughts' ? 'Thoughts' : hit.field === 'planSummary' ? 'Plan' : 'Message'
          return <RowButton key={`${hit.chatId}:${hit.messageIndex}:${hit.field}`} type="button"
            className="uam-sb-hit block w-full rounded-md px-2 py-1 text-left text-xs" 
            disabled={searchNavigation?.phase === 'loading'}
            onClick={() => {
              void jumpToChatSearchHit(hit, hitRequestId).then((opened) => {
                if (!opened && latestDeepSearchRequestRef.current === hitRequestId) setDeepSearchError('Search result changed. Search again to open the message.')
              })
            }}>
            <span className="block truncate"><span className="font-medium">{session.name}</span><span style={{ color: 'var(--text-3)' }}> · {source} {hit.messageIndex + 1}</span></span>
            <span className="uam-sb-hit__excerpt block line-clamp-2">{hit.excerpt}</span>
          </RowButton>
        })}
      </div>}
      <div
        data-testid="sidebar-tree-scroll"
        className="flex-1 overflow-y-auto overflow-x-hidden py-1"
        style={{ borderTop: '1px solid var(--border)' }}
      >
        {bootstrapPending ? <SidebarLoading /> : <FolderTree searchQuery={searchQuery} deepSearchSessionIds={deepSearch ? deepSearchSessionIds : undefined} filters={filters} />}
      </div>
      <SidebarDeletionProgress />
      <div
        className="flex-shrink-0 p-3"
        style={{
          borderTop: '1px solid var(--border)',
          background: 'color-mix(in srgb, var(--sidebar-bg) 92%, var(--surface))',
        }}
      >
        <Button
          variant="primary"
          size="lg"
          block
          leadingIcon={<Plus size={16} />}
          title={`New chat (${shortcutLabel('newChat')})`}
          onClick={() => setNewChatModalOpen(true)}
          {...warmPanelOn(loadNewChatPanel)}
        >
          New chat
          <kbd className="uam-btn__kbd" aria-hidden>{shortcutLabel('newChat')}</kbd>
        </Button>
      </div>
    </div>
  )
}

// Large installs load the saved chat list after the window opens; an empty tree here would read as "no chats".
function SidebarLoading() {
  return (
    <div role="status" aria-label="Loading chats" aria-busy="true" className="flex flex-col gap-3 px-3 py-2">
      <span className="sr-only">Loading chats…</span>
      {[62, 78, 54, 70, 46, 66].map((width, index) => (
        <div key={index} className="flex items-center gap-2" aria-hidden>
          <span className="uam-skeleton uam-icon-skeleton" style={{ width: 14, height: 14, flexShrink: 0 }} />
          <span className="uam-skeleton uam-icon-skeleton" style={{ width: `${width}%`, height: 10 }} />
        </div>
      ))}
    </div>
  )
}
