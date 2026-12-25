import { useCallback, useEffect, useRef, useState } from 'react'
import { ChevronRight, RefreshCw } from 'lucide-react'
import type { ChatFileChangeReceipt, ChatFileChangeReceiptsResponse } from '../../store/cpp/types'
import { useAppStore } from '../../store/useAppStore'
import { Button, Notice, Presence, RowButton } from '../ui'
import { RepositoryDiffDialog } from '../shared/RepositoryDiffDialog'
import '../shared/review.css'
import { CODEX_CLI_PROVIDER_ID } from '../../utils/providerMetadata'

function receiptOperation(receipt: ChatFileChangeReceipt): string {
  const operation = typeof receipt.kind === 'string' ? receipt.kind : receipt.kind.type
  return typeof operation === 'string' ? operation : ''
}

function receiptStatus(receipt: ChatFileChangeReceipt): string {
  if (receipt.destinationPath) return 'R'
  const operation = receiptOperation(receipt)
  return operation === 'delete' ? 'D' : operation === 'add' ? 'A' : operation === 'update' ? 'M' : '?'
}

/** Same colour rule as the workspace changed-files list. */
function statusColor(status: string): string {
  return status === 'A' || status === '?' ? 'var(--success)' : status === 'D' ? 'var(--error)' : status === 'R' ? 'var(--info)' : 'var(--warning)'
}

/** Changed lines in a patch. `---` and `+++` are file headers only before the first hunk; inside one they are changed lines
 * whose text starts with `--` or `++`. A patch without hunks has no headers, and for a created or deleted file Codex records
 * the file's whole text instead of a patch. */
function receiptStats(receipt: ChatFileChangeReceipt): { additions: number; deletions: number } {
  const patch = receipt.patch
  const headerless = !/^@@ -\d/m.test(patch)
  const operation = receiptOperation(receipt)
  if (headerless && (operation === 'add' || operation === 'delete')) {
    const lines = patch ? patch.replace(/\n$/, '').split('\n').length : 0
    return operation === 'add' ? { additions: lines, deletions: 0 } : { additions: 0, deletions: lines }
  }
  let counting = headerless
  let additions = 0
  let deletions = 0
  for (const line of patch.split('\n')) {
    if (line.startsWith('@@')) counting = true
    else if (line.startsWith('diff ') || line.startsWith('Index: ')) counting = headerless
    else if (counting && line.startsWith('+')) additions++
    else if (counting && line.startsWith('-')) deletions++
  }
  return { additions, deletions }
}

function baseName(path: string): string {
  return path.split(/[\\/]/).pop() || path
}

function folderSegments(path: string): string[] {
  return path.split(/[\\/]/).slice(0, -1)
}

/** Where a moved file came from and went. When space is short the part both folders share gives way first, then the middle, so
 * the folder that changed and the last one stay readable. The row's title and accessible name hold the full paths. */
function MovedFolders({ from, to }: { from: string[]; to: string[] }) {
  let shared = 0
  while (shared < Math.min(from.length, to.length) - 1 && from[shared] === to[shared]) shared++
  const folder = (segments: string[]) => {
    const start = segments.slice(0, shared).join('/')
    const middle = segments.slice(shared, -1).join('/')
    return <span className="uam-rv-file__folder">
      {start && <span data-part="start">{start}/</span>}
      {middle && <span data-part="middle">{middle}/</span>}
      <span>{segments[segments.length - 1] ?? 'Top folder'}</span>
    </span>
  }
  return <span className="uam-rv-file__move">{folder(from)}<span>→</span>{folder(to)}</span>
}

function ChangeBar({ additions, deletions, max }: { additions: number; deletions: number; max: number }) {
  return <span className="uam-rv-bar" aria-hidden>
    <span className="uam-rv-bar__fill" style={{ width: `${((additions + deletions) / max) * 100}%` }}>
      <span className="uam-rv-bar__add" style={{ flexGrow: additions }} />
      <span className="uam-rv-bar__del" style={{ flexGrow: deletions }} />
    </span>
  </span>
}

function readableReceiptTime(value: string): string {
  if (!value) return ''
  const date = new Date(value)
  return Number.isNaN(date.getTime()) ? 'Time unavailable' : date.toLocaleString([], { dateStyle: 'medium', timeStyle: 'short' })
}

/** Reviews immutable provider patches, independently of current workspace commit selection. */
export function RecordedChatEdits({ chatId, workspaceDirectory, workspaceWorktreeDirectory, executionHostId }: {
  chatId: string
  workspaceDirectory?: string
  workspaceWorktreeDirectory?: string
  executionHostId?: string
}) {
  const getReceipts = useAppStore((state) => state.getChatFileChangeReceipts)
  const [receipts, setReceipts] = useState<ChatFileChangeReceipt[]>([])
  const [omitted, setOmitted] = useState(0)
  const [loading, setLoading] = useState(true)
  const [error, setError] = useState('')
  const [selected, setSelected] = useState<ChatFileChangeReceipt | null>(null)
  const generation = useRef(0)
  const refresh = useCallback(async () => {
    const request = ++generation.current
    setLoading(true)
    setError('')
    setReceipts([])
    setSelected(null)
    let data: ChatFileChangeReceiptsResponse | undefined
    let failure = ''
    try { data = await getReceipts(chatId) }
    catch (reason) { failure = reason instanceof Error ? reason.message : 'Could not load recorded chat edits.' }
    const current = useAppStore.getState()
    const session = current.sessions.find((item) => item.id === chatId)
    if (generation.current !== request || current.activeSessionId !== chatId || !session ||
      session.workspaceDirectory !== workspaceDirectory || session.workspaceWorktreeDirectory !== workspaceWorktreeDirectory || session.executionHostId !== executionHostId) return
    setLoading(false)
    if (failure) { setError(failure); return }
    if (data?.chatId !== chatId || data.scope !== 'recorded-provider-edits' || !Array.isArray(data.receipts) ||
      data.receipts.some((item) => !item || typeof item !== 'object' || item.chatId !== chatId || item.providerId !== CODEX_CLI_PROVIDER_ID || typeof item.path !== 'string' || typeof item.patch !== 'string' || typeof item.destinationPath !== 'string' ||
        !Number.isSafeInteger(item.messageIndex) || item.messageIndex < 0 || typeof item.toolCallId !== 'string' || typeof item.messageCreatedAt !== 'string' ||
        !(typeof item.kind === 'string' || item.kind !== null && typeof item.kind === 'object' && !Array.isArray(item.kind)))) {
      setError('Recorded chat edits returned an invalid response.')
      return
    }
    setReceipts(data.receipts)
    setOmitted(Number.isSafeInteger(data.omittedCount) && data.omittedCount > 0 ? data.omittedCount : 0)
  }, [chatId, workspaceDirectory, workspaceWorktreeDirectory, executionHostId, getReceipts])
  useEffect(() => {
    void refresh()
    return () => { generation.current += 1 }
  }, [refresh])
  const recordedDiff = useCallback(async () => selected?.patch ?? '', [selected])
  const maxChange = receipts.reduce((max, item) => { const stats = receiptStats(item); return Math.max(max, stats.additions + stats.deletions) }, 1)
  return <div className="flex min-h-0 flex-1 flex-col px-3 py-3">
    <div className="mb-3 flex items-center gap-2 text-xs">
      <span className="min-w-0 flex-1">Completed Codex edits. Read-only saved changes.</span>
      <Button type="button" size="sm" variant="ghost" leadingIcon={<RefreshCw size={13} aria-hidden />} disabled={loading} onClick={() => { void refresh() }}>Refresh</Button>
    </div>
    {loading ? <p role="status" className="text-xs">Loading recorded chat edits…</p> : error ? <Notice tone="error" title="Could not load edits" dismissible={false} dismissLabel="Dismiss" actions={<Button type="button" size="sm" variant="ghost" leadingIcon={<RefreshCw size={13} aria-hidden />} onClick={() => { void refresh() }}>Retry</Button>}>
      {error}
    </Notice> : <>
      {receipts.length === 0 && <p role="status" className="text-xs">No Codex edits recorded. Shell and other providers are not shown.</p>}
      {omitted > 0 && <p role="status" className="mb-2 text-xs">{omitted} saved edit{omitted === 1 ? '' : 's'} could not be shown within supported limits.</p>}
      <div className="min-h-0 overflow-auto">{receipts.map((receipt, index) => {
        const stats = receiptStats(receipt)
        const cut = Math.max(receipt.path.lastIndexOf('/'), receipt.path.lastIndexOf('\\'))
        const dir = cut > 0 ? receipt.path.slice(0, cut) : ''
        const from = folderSegments(receipt.path)
        const to = folderSegments(receipt.destinationPath)
        const moved = Boolean(receipt.destinationPath) && from.join('/') !== to.join('/')
        const newName = receipt.destinationPath ? baseName(receipt.destinationPath) : ''
        const name = newName && newName !== baseName(receipt.path) ? `${baseName(receipt.path)} → ${newName}` : baseName(receipt.path)
        return <div key={`${receipt.messageIndex}:${receipt.toolCallId}:${index}`} className="uam-rv-file group" data-moved={moved || undefined} style={{ color: 'var(--text-2)' }}>
          <RowButton
            type="button"
            className="uam-rv-file__open"
            aria-label={`Review recorded edit ${index + 1}: ${receipt.path}${receipt.destinationPath ? `, renamed to ${receipt.destinationPath}` : ''}`}
            title={`${receipt.path}${receipt.destinationPath ? ` → ${receipt.destinationPath}` : ''}`}
            onClick={() => setSelected(receipt)}
          >
            <span className="uam-rv-file__status" style={{ color: statusColor(receiptStatus(receipt)) }}>{receiptStatus(receipt)}</span>
            <span className="uam-rv-file__path">
              <span className="uam-rv-file__name">{name}</span>
              {dir && !moved && <span className="uam-rv-file__dir">{dir}</span>}
            </span>
            <span className="uam-rv-file__stat">
              <span className="uam-rv-stat">
                <ChangeBar additions={stats.additions} deletions={stats.deletions} max={maxChange} />
                <span className="uam-rv-stat__add" style={{ color: 'var(--success)' }}>+{stats.additions}</span>
                <span className="uam-rv-stat__del" style={{ color: 'var(--error)' }}>-{stats.deletions}</span>
              </span>
            </span>
            {moved && <MovedFolders from={from} to={to} />}
            <span className="sr-only">Message {receipt.messageIndex + 1}{receipt.messageCreatedAt ? <> · <time dateTime={receipt.messageCreatedAt} title={receipt.messageCreatedAt}>{readableReceiptTime(receipt.messageCreatedAt)}</time></> : ''}</span>
            <ChevronRight size={13} aria-hidden className="uam-rv-file__chevron" style={{ color: 'var(--text-3)' }} />
          </RowButton>
        </div>
      })}</div>
    </>}
    <Presence open={Boolean(selected)}>{selected && <RepositoryDiffDialog chatId={chatId} vcsType="git" sourcePath={selected.destinationPath || selected.path} comparisonLabel="Recorded agent edit" file={{ path: `Recorded edit: ${selected.path}`, status: receiptStatus(selected), staged: false, binary: false, ...receiptStats(selected) }} getDiff={recordedDiff} onClose={() => setSelected(null)} />}</Presence>
  </div>
}
