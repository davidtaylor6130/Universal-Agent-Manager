import { useId, useLayoutEffect, useRef, useState } from 'react'
import type { ReactNode } from 'react'
import { Button, Notice, Reveal, StatusDot, Tooltip, cx } from '../ui'
import type { ButtonProps, StatusTone } from '../ui'
import './settings-shell.css'
import './settings-motion.css'

/**
 * The one settings layout language, modelled on the MCP Servers page:
 * an uppercase section label with a one-line description, then a bordered
 * card of rows. A row puts its title and description on the left and its
 * control on the right; wide inputs use SettingsField instead. Descriptions are
 * one line: they truncate, and the full text is in the tooltip.
 */
/**
 * Mounts a conditional block with the settings enter/exit motion. While closing, the last
 * content stays rendered so the exit animates; reduced motion and Motion Off unmount at once.
 */
export function SettingsSection({ title, description, actions, children, flush = false, className }: {
  title: string
  description?: ReactNode
  /** Right-aligned section actions (secondary buttons, icon buttons). */
  actions?: ReactNode
  children: ReactNode
  /** Remove card padding for edge-to-edge lists and tables. */
  flush?: boolean
  className?: string
}) {
  return (
    <section aria-label={title} className={cx('uam-set-section', className)}>
      <header className="uam-set-section__head">
        <div className="min-w-0">
          <h3 className="uam-label uam-set-section__title">{title}</h3>
          {description && <Tooltip label={typeof description === 'string' ? description : undefined}><p className="uam-set-section__desc">{description}</p></Tooltip>}
        </div>
        {actions && <div className="uam-set-section__actions">{actions}</div>}
      </header>
      <div className={cx('uam-set-card', flush && 'uam-set-card--flush')}>{children}</div>
    </section>
  )
}

const CONTROL_GROUPS = '[role="group"], [role="radiogroup"]'
const DESCRIBED_CONTROLS = `input, select, textarea, button, ${CONTROL_GROUPS}`

/** One setting: text on the left, its control on the right. Stacks on narrow widths. */
export function SettingRow({ title, description, control, icon, children, htmlFor, status }: {
  title: ReactNode
  description?: ReactNode
  control?: ReactNode
  /** Leading icon or provider logo. */
  icon?: ReactNode
  /** Extra content shown under the row (expanded detail, inline errors). */
  children?: ReactNode
  htmlFor?: string
  /** Muted status line under the description (what is happening, not what you set). */
  status?: ReactNode
}) {
  const Title = htmlFor ? 'label' : 'div'
  const descriptionId = useId()
  const statusId = useId()
  const controlRef = useRef<HTMLDivElement>(null)
  const hasDescription = Boolean(description)
  const hasStatus = Boolean(status)
  const hasControl = Boolean(control)
  // Controls are arbitrary nodes, so the row links its description/status to each focusable control (or its group).
  // An observer re-links when a control re-renders or a tooltip rewrites its own aria-describedby.
  useLayoutEffect(() => {
    const host = controlRef.current
    if (!host) return
    const ids = [hasDescription ? descriptionId : '', hasStatus ? statusId : ''].filter(Boolean)
    const link = () => {
      for (const element of host.querySelectorAll<HTMLElement>(DESCRIBED_CONTROLS)) {
        const group = element.parentElement?.closest(CONTROL_GROUPS)
        if (group && host.contains(group)) continue
        const current = element.getAttribute('aria-describedby')?.split(/\s+/).filter(Boolean) ?? []
        // Keep the control's own ids; replace this row's ids so a removed status line is not left referenced.
        const next = [...new Set([...current.filter((id) => id !== descriptionId && id !== statusId), ...ids])].join(' ')
        if (next === current.join(' ')) continue
        if (next) element.setAttribute('aria-describedby', next)
        else element.removeAttribute('aria-describedby')
      }
    }
    link()
    const observer = new MutationObserver(link)
    observer.observe(host, { subtree: true, childList: true, attributes: true, attributeFilter: ['aria-describedby'] })
    return () => observer.disconnect()
  }, [hasDescription, hasStatus, descriptionId, statusId, hasControl])
  return (
    <div className="uam-set-row">
      <div className="uam-set-row__main">
        {icon && <span className="uam-set-row__icon">{icon}</span>}
        <div className="min-w-0">
          <Title className="uam-set-row__title" {...(htmlFor ? { htmlFor } : {})}>{title}</Title>
          {description && <Tooltip label={typeof description === 'string' ? description : undefined}><div id={descriptionId} className="uam-set-row__desc">{description}</div></Tooltip>}
          <Reveal open={Boolean(status)} id={statusId} className="uam-set-row__status">{status}</Reveal>
        </div>
        {control && <div ref={controlRef} className="uam-set-row__control">{control}</div>}
      </div>
      {children && <div className="uam-set-row__extra">{children}</div>}
    </div>
  )
}

/** Settings save action: busy while pending, with the pending label announced politely. A `loading` spinner keeps the label visible. */
export function SaveButton({ saving, pendingLabel = 'Saving…', variant = 'primary', size = 'sm', children, ...props }: ButtonProps & { saving: boolean; pendingLabel?: string }) {
  return <>
    <Button variant={variant} size={size} aria-busy={saving || undefined} {...props}>{saving && !props.loading ? pendingLabel : children}</Button>
    <span className="sr-only" role="status" aria-live="polite">{saving ? pendingLabel : ''}</span>
  </>
}

/** Label above a wide input (paths, text areas, multi-column forms). */
export function SettingsField({ label, hint, children, htmlFor }: { label: ReactNode; hint?: ReactNode; children: ReactNode; htmlFor?: string }) {
  return (
    <div className="uam-set-field">
      <label className="uam-set-field__label" htmlFor={htmlFor}>{label}</label>
      {children}
      {hint && <div className="uam-set-field__hint">{hint}</div>}
    </div>
  )
}

/** Animated placeholder while a settings page or section loads. */
export function SettingsLoading({ label = 'Loading settings', rows = 3 }: { label?: string; rows?: number }) {
  return (
    <div role="status" aria-busy="true" aria-label={label} className="uam-set-section">
      <div className="uam-set-section__head"><span className="uam-label uam-set-section__title">{label}…</span></div>
      <div className="uam-set-card"><SkeletonRows rows={rows} /></div>
    </div>
  )
}

/** Shown in a settings card in place of a list that could not be read. It stays until the retry answers, and focus then stays in the section. */
export function LoadFailure({ title, detail, onRetry }: { title: string; detail: string; onRetry: () => Promise<void> }) {
  const [retrying, setRetrying] = useState(false)
  const retry = async (button: HTMLElement) => {
    if (retrying) return
    const section = button.closest('section')
    setRetrying(true)
    await onRetry()
    setRetrying(false)
    requestAnimationFrame(() => {
      if (!section || button.isConnected || document.activeElement !== document.body) return
      section.tabIndex = -1
      section.focus()
    })
  }
  return <div className="py-3"><Notice tone="error" title={title} dismissible={false}
    actions={<Button size="sm" aria-busy={retrying || undefined} onClick={(event) => void retry(event.currentTarget)}>Retry</Button>}>{detail}</Notice></div>
}

/** The same skeleton for a list inside a SettingsSection, whose heading and card are already on screen. */
export function SettingsLoadingRows({ label, rows = 3 }: { label: string; rows?: number }) {
  return <div role="status" aria-busy="true" aria-label={label}><SkeletonRows rows={rows} /></div>
}

function SkeletonRows({ rows }: { rows: number }) {
  return <>{Array.from({ length: rows }, (_, index) => (
    <div key={index} className="uam-set-row" aria-hidden>
      <div className="uam-set-row__main">
        <div className="min-w-0 flex-1 grid gap-1.5">
          <div className="uam-skeleton uam-set-skeleton" style={{ width: `${38 + (index * 17) % 30}%` }} />
          <div className="uam-skeleton uam-set-skeleton uam-set-skeleton--thin" style={{ width: `${55 + (index * 23) % 30}%` }} />
        </div>
        <div className="uam-skeleton uam-set-skeleton uam-set-skeleton--control" />
      </div>
    </div>
  ))}</>
}

/** Status mark with its state. Success and error boxes show no state text, so the word becomes their accessible name; other tones keep it visible. */
export function StatusMark({ tone, label, size }: { tone: StatusTone; label: string; size?: number }) {
  return tone === 'success' || tone === 'error'
    ? <span role="img" aria-label={label}><StatusDot tone={tone} size={size} /></span>
    : <><StatusDot tone={tone} size={size} />{label}</>
}
