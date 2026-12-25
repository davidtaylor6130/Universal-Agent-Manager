import { useLayoutEffect, useRef, useState, useSyncExternalStore } from 'react'
import { AppWindow, Download, ExternalLink, Maximize2, Minimize2 } from 'lucide-react'
import { Card, IconButton, Notice, motionAllowed } from '../ui'
import { CopyTextButton } from './StatusHelpers'
import { useAppStore } from '../../store/useAppStore'
import { useResolvedTheme } from '../../hooks/useTheme'
import { isCefContext, sendToCEF } from '../../ipc/cefBridge'
import { HTML_VIEW_SANDBOX, htmlViewFrameUrl, prepareHtmlViewDocument } from './htmlView'
import './HtmlViewCard.css'

/** Motion Off (root data-motion) or the system reduced-motion request, kept live so the frame can follow changes. */
function subscribeMotion(onChange: () => void) {
  const observer = new MutationObserver(onChange)
  observer.observe(document.documentElement, { attributes: true, attributeFilter: ['data-motion'] })
  const query = typeof window.matchMedia === 'function' ? window.matchMedia('(prefers-reduced-motion: reduce)') : null
  query?.addEventListener?.('change', onChange)
  return () => { observer.disconnect(); query?.removeEventListener?.('change', onChange) }
}

/** One frame load per document: scheme and motion are baked into the page, so a change remounts this (keyed by the card). */
function HtmlViewFrame({ title, html, scheme, stillMotion }: { title: string; html: string; scheme: 'light' | 'dark'; stillMotion: boolean }) {
  const sent = useRef(false)
  return (
    <iframe
      className="uam-html-view__frame"
      title={title}
      src={htmlViewFrameUrl()}
      sandbox={HTML_VIEW_SANDBOX}
      referrerPolicy="no-referrer"
      style={{ colorScheme: scheme }}
      onLoad={(event) => {
        // The host replaces itself with the page; later load events belong to the page, not the host. The page cannot
        // bring the host back: Chromium refuses a sandboxed frame's navigation to this display-isolated scheme.
        if (sent.current) return
        sent.current = true
        event.currentTarget.contentWindow?.postMessage({ type: 'uam-html-view', html: prepareHtmlViewDocument(html, { scheme, stillMotion }) }, '*')
      }}
    />
  )
}

/**
 * Agent-published HTML page in a sandboxed frame. The frame has an opaque origin (no allow-same-origin)
 * and loads UAM's frame host, which runs under its own no-network policy; the page cannot reach the
 * bridge, app storage or the parent document. Only the page text is ever sent into the frame.
 * The page loads as soon as the card is shown.
 */
export function HtmlViewCard({ title, html }: { title: string; html: string }) {
  const theme = useAppStore((s) => s.theme)
  const customThemes = useAppStore((s) => s.customThemes)
  const scheme = useResolvedTheme(theme, customThemes)
  const [expanded, setExpanded] = useState(false)
  const [failure, setFailure] = useState('')
  const stillMotion = !useSyncExternalStore(subscribeMotion, motionAllowed, () => false)
  const native = isCefContext()
  // A changed page under the same card gets a new frame, because a frame accepts one page only.
  const page = useRef({ html, revision: 0 })
  if (page.current.html !== html) page.current = { html, revision: page.current.revision + 1 }

  // The chat holds its end in place while it grows, which would push the top of an expanded page out of view.
  // This observer is newer than the chat's own, so it runs after it and before anything is painted.
  const header = useRef<HTMLDivElement>(null)
  useLayoutEffect(() => {
    if (!expanded || !header.current) return
    const observer = new ResizeObserver(() => {
      observer.disconnect()
      header.current?.scrollIntoView?.({ block: 'start' })
    })
    observer.observe(header.current)
    return () => observer.disconnect()
  }, [expanded])

  const run = async (action: 'openHtmlView' | 'saveHtmlView', fallback: string) => {
    setFailure('')
    try {
      const response = await sendToCEF({ action, payload: { title, html } })
      if (!response.ok) setFailure(response.error || fallback)
    } catch {
      setFailure(fallback)
    }
  }

  return (
    <Card elevation={0} flush className={expanded ? 'uam-html-view uam-html-view--expanded' : 'uam-html-view'} role="group" aria-label={`HTML view: ${title}`}>
      <div ref={header} className="uam-html-view__header">
        <AppWindow size={14} className="uam-html-view__icon" aria-hidden />
        <span className="uam-html-view__title" title={title}>{title}</span>
        <span className="uam-html-view__kind">HTML view</span>
        <span className="uam-html-view__actions">
          <IconButton size="sm" icon={expanded ? <Minimize2 size={14} /> : <Maximize2 size={14} />} label={expanded ? 'Collapse HTML view' : 'Expand HTML view'}
            aria-expanded={expanded} onClick={() => setExpanded((value) => !value)} />
          {native && <IconButton size="sm" icon={<ExternalLink size={14} />} label="Open in browser" tooltip="Open in the system browser"
            onClick={() => void run('openHtmlView', 'The HTML view could not be opened in the browser.')} />}
          <CopyTextButton text={html} label="Copy HTML source" title="Copy HTML source" />
          {native && <IconButton size="sm" icon={<Download size={14} />} label="Save as HTML file" tooltip="Save as .html file"
            onClick={() => void run('saveHtmlView', 'The HTML view could not be saved.')} />}
        </span>
      </div>
      {failure && <div className="uam-html-view__notice"><Notice tone="error" title="HTML view action failed" dismissLabel="Dismiss HTML view error" onDismiss={() => setFailure('')}>{failure}</Notice></div>}
      {/* The live and saved transcripts are separate trees, so the page reloads once when its turn ends. */}
      <HtmlViewFrame key={`${scheme}:${stillMotion}:${page.current.revision}`} title={title} html={html} scheme={scheme} stillMotion={stillMotion} />
    </Card>
  )
}
