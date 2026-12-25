import { FilePreviewDialog } from './FilePreviewDialog'
import { useEffect, useState } from 'react'
import { Columns2, FileText, Rows3 } from 'lucide-react'
import type { VcsChangedFile, VcsType } from '../../store/useAppStore'
import { CopyTextButton } from '../chat/StatusHelpers'
import { Button, Dialog, Notice, Tooltip } from '../ui'
import './review.css'
import { UnifiedDiff } from './UnifiedDiff'

const NARROW_QUERY = '(max-width: 640px)'

export function RepositoryDiffDialog({
  chatId,
  file,
  vcsType,
  comparisonRef,
  getDiff,
  onClose,
  sourcePath,
  comparisonLabel,
  zIndex = 1000,
  showFileStats = true,
  inspectable = true,
}: {
  chatId: string
  file: VcsChangedFile
  vcsType: VcsType
  comparisonRef?: string
  getDiff: (chatId: string, path: string, vcsType: VcsType, comparisonRef?: string) => Promise<string>
  onClose: () => void
  sourcePath?: string
  comparisonLabel?: string
  zIndex?: number
  showFileStats?: boolean
  /** False when the diff is not of the current workspace file, such as a past revision. */
  inspectable?: boolean
}) {
  const [diff, setDiff] = useState<string | null>(file.binary ? '' : null)
  const [error, setError] = useState('')
  const [inspection, setInspection] = useState<{ chatId: string; path: string } | null>(null)
  const inspecting = inspection?.chatId === chatId && inspection.path === (sourcePath ?? file.path)
  const [layout, setLayout] = useState<'unified' | 'split'>(() => {
    try { return localStorage.getItem('uam-diff-layout') === 'unified' ? 'unified' : 'split' } catch { return 'split' }
  })
  // Narrow screens always get one horizontally scrollable column; the remembered preference returns when wider.
  const [narrow, setNarrow] = useState(() => typeof window.matchMedia === 'function' && window.matchMedia(NARROW_QUERY).matches)
  useEffect(() => {
    if (typeof window.matchMedia !== 'function') return
    const query = window.matchMedia(NARROW_QUERY)
    const update = () => setNarrow(query.matches)
    query.addEventListener?.('change', update)
    return () => query.removeEventListener?.('change', update)
  }, [])
  const shownLayout = narrow ? 'unified' : layout
  const chooseLayout = (next: 'unified' | 'split') => {
    setLayout(next)
    try { localStorage.setItem('uam-diff-layout', next) } catch { /* The view still works when storage is unavailable. */ }
  }

  useEffect(() => {
    if (file.binary) {
      setDiff('')
      setError('')
      return
    }
    let cancelled = false
    setDiff(null)
    setError('')
    void (comparisonRef ? getDiff(chatId, file.path, vcsType, comparisonRef) : getDiff(chatId, file.path, vcsType))
      .then((nextDiff) => {
        if (!cancelled) setDiff(nextDiff)
      })
      .catch((reason) => {
        if (!cancelled) setError(reason instanceof Error ? reason.message : 'Failed to load this diff.')
      })
    return () => { cancelled = true }
  }, [chatId, comparisonRef, file.binary, file.path, getDiff, vcsType])


  // Inspecting replaces this dialog's content in place; closing the inspection returns to the diff.
  if (inspecting) return <FilePreviewDialog zIndex={zIndex} chatId={chatId} reference={{ path: inspection.path }} onClose={() => setInspection(null)} onBack={() => setInspection(null)} />

  return (
    <Dialog size="xl" zIndex={zIndex} flush label={`Changes in ${file.path}`} closeLabel="Close file changes" onClose={onClose}
      maxHeight="88vh" onMouseDown={(event) => event.stopPropagation()}
      icon={<FileText size={16} />}
      title={<Tooltip label={file.path}><span className="block truncate">{file.path}</span></Tooltip>}
      description={(comparisonLabel || comparisonRef || showFileStats) ? <div className="flex min-w-0 items-center gap-2 text-xs" style={{ color: 'var(--text-3)' }}>
        {(comparisonLabel || comparisonRef) && <span className="truncate">{comparisonLabel || `Against ${comparisonRef}`}</span>}
        {showFileStats && <span className="uam-rv-stat shrink-0">
          <span style={{ color: 'var(--text-3)' }}>{file.status.trim() || 'M'}</span>
          {!file.binary && <><span style={{ color: 'var(--success)' }}>+{file.additions}</span><span style={{ color: 'var(--error)' }}>-{file.deletions}</span></>}
        </span>}
      </div> : undefined}
      headerActions={<>
        {inspectable && <Button type="button" size="sm" variant="ghost" onClick={() => setInspection({ chatId, path: sourcePath ?? file.path })}>Inspect file</Button>}
        {!file.binary && !narrow && <div role="group" aria-label="Diff layout" className="uam-rv-segmented">
          {/* ui: raw buttons kept — per-option Tooltip and aria-label ("... diff view") that SegmentedControl options cannot carry */}
          <Tooltip label="Unified diff view"><button type="button" aria-label="Unified diff view" aria-pressed={layout === 'unified'} onClick={() => chooseLayout('unified')}><Rows3 size={14} aria-hidden />Unified</button></Tooltip>
          <Tooltip label="Split diff view"><button type="button" aria-label="Split diff view" aria-pressed={layout === 'split'} onClick={() => chooseLayout('split')}><Columns2 size={14} aria-hidden />Split</button></Tooltip>
        </div>}
        {diff && <CopyTextButton text={diff} label="Copy diff" title="Copy file diff" />}
      </>}>
        <div className="min-h-0 flex-1 flex flex-col overflow-auto" style={{ background: 'var(--bg)' }}>
          {file.binary ? (
            <div className="p-6 text-center text-sm" style={{ color: 'var(--text-2)' }}>Binary changes cannot be previewed.</div>
          ) : error ? (
            <div className="m-4"><Notice tone="error" dismissLabel="Dismiss">{error}</Notice></div>
          ) : diff === null ? (
            <div role="status" className="p-6 text-center text-sm" style={{ color: 'var(--text-3)' }}>Loading file changes…</div>
          ) : diff.length === 0 ? (
            <div className="p-6 text-center text-sm" style={{ color: 'var(--text-2)' }}>No textual diff is available for this file.</div>
          ) : (
            <>
              {/* Native replaces each byte that is not UTF-8 with U+FFFD, so the text shown is not exactly the file's. */}
              {diff.includes('\uFFFD') && <div className="m-3 shrink-0"><Notice tone="warning" dismissible={false}>Some characters in this file are not UTF-8 and are shown as �. A copied patch may not apply to those lines.</Notice></div>}
              <UnifiedDiff key={`${chatId}:${file.path}:${comparisonRef ?? ""}`} diff={diff} path={file.path} layout={shownLayout} />
            </>
          )}
        </div>
    </Dialog>
  )
}
