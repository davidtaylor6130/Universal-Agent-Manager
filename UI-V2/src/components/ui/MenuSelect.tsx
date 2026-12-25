import { KeyboardEvent, ReactNode, useEffect, useId, useLayoutEffect, useRef, useState } from 'react'
import { Check, ChevronDown } from 'lucide-react'
import { ViewportMenu } from './ViewportMenu'
import { Badge } from './Badge'

export interface MenuSelectOption {
  value: string
  label: string
  description?: string
  icon?: ReactNode
  disabled?: boolean
  group?: string
  /** Short read-only label shown after the option label in the list, such as Delegate-only. */
  badge?: string
}

export function MenuSelect({
  id,
  describedBy,
  label,
  value,
  options,
  onChange,
  disabled = false,
  placeholder,
  matchTriggerWidth = false,
  listMaxHeight = 240,
  fitWithinDialog = false,
  listHeader,
  onOpenChange,
}: {
  /** Applied to the trigger button so a `<label htmlFor>` can reference it. */
  id?: string
  /** Id of text explaining the control, such as why it is disabled. */
  describedBy?: string
  label: string
  value: string
  options: MenuSelectOption[]
  onChange: (value: string) => void
  disabled?: boolean
  /** Trigger text when no option matches value (for action pickers). */
  placeholder?: string
  /** Keep long labels wrapped within the trigger's width instead of widening the menu. */
  matchTriggerWidth?: boolean
  /** Height cap of the option list, which scrolls beyond it; lower it for a picker near the bottom of a dialog. */
  listMaxHeight?: number
  /** Keep the list inside the dialog holding the picker: it opens on the side with room there and caps its height to it. */
  fitWithinDialog?: boolean
  /** A note at the top of the open list, such as one reason shared by its disabled options, so it stays visible. */
  listHeader?: ReactNode
  /** Told when the list opens or closes, for example to hide text the open list repeats from assistive technology. */
  onOpenChange?: (open: boolean) => void
}) {
  const [open, setOpen] = useState(false)
  const [placement, setPlacement] = useState<{ side: 'top' | 'bottom'; maxHeight: number }>({ side: 'bottom', maxHeight: listMaxHeight })
  const [focusIndex, setFocusIndex] = useState(0)
  const rootRef = useRef<HTMLDivElement>(null)
  const triggerRef = useRef<HTMLButtonElement>(null)
  const listRef = useRef<HTMLDivElement>(null)
  const optionRefs = useRef<Array<HTMLButtonElement | null>>([])
  const triggerWidth = useRef<number>()
  const listId = useId()
  const matchIndex = options.findIndex((option) => option.value === value)
  const selectedIndex = Math.max(0, matchIndex)
  const selected = matchIndex < 0 && placeholder !== undefined ? undefined : options[selectedIndex]

  const onOpenChangeRef = useRef(onOpenChange)
  onOpenChangeRef.current = onOpenChange
  const reportedOpen = useRef(false)
  useEffect(() => {
    if (reportedOpen.current === open) return
    reportedOpen.current = open
    onOpenChangeRef.current?.(open)
  }, [open])

  // A list too tall for its cap ends after a whole option instead of cutting one in half.
  useLayoutEffect(() => {
    const list = listRef.current
    if (!open || !list || list.scrollHeight <= list.clientHeight) return
    const ends = optionRefs.current.slice(0, options.length).map((option) => option ? option.offsetTop + option.offsetHeight : 0)
    const last = Math.max(0, ...ends.filter((end) => end <= list.clientHeight))
    const maxHeight = last + list.offsetHeight - list.clientHeight
    if (last > 0) setPlacement((current) => current.maxHeight === maxHeight ? current : { ...current, maxHeight })
  }, [open, options, placement])

  useEffect(() => {
    if (!open) return
    setFocusIndex(options[selectedIndex]?.disabled ? options.findIndex((option) => !option.disabled) : selectedIndex)
    const onPointerDown = (event: MouseEvent) => {
      const target = event.target as Node
      if (!rootRef.current?.contains(target) && !listRef.current?.contains(target)) setOpen(false)
    }
    document.addEventListener('mousedown', onPointerDown)
    return () => document.removeEventListener('mousedown', onPointerDown)
  }, [open, selectedIndex])

  useEffect(() => {
    if (!open) return
    if (options[focusIndex]?.disabled) {
      setFocusIndex(options.findIndex((option) => !option.disabled))
      return
    }
    const focusOption = () => {
      if (options[focusIndex]) optionRefs.current[focusIndex]?.focus()
      else triggerRef.current?.focus()
    }
    focusOption()
    // ViewportMenu is hidden until its first layout pass; browsers reject focus there.
    const frame = requestAnimationFrame(focusOption)
    return () => cancelAnimationFrame(frame)
  }, [focusIndex, open, options])

  /** Below the trigger unless the dialog it sits in has more room above; never taller than that room. */
  const listPlacement = (): { side: 'top' | 'bottom'; maxHeight: number } => {
    const dialog = fitWithinDialog ? triggerRef.current?.closest('[role="dialog"], [role="alertdialog"]') : null
    const trigger = triggerRef.current?.getBoundingClientRect()
    if (!dialog || !trigger) return { side: 'bottom', maxHeight: listMaxHeight }
    // An Overlay layer that is itself the dialog fills the screen; the visible panel is its child holding the picker.
    let panel: Element = dialog
    if (dialog.classList.contains('uam-overlay')) {
      for (let element: Element | null = triggerRef.current!; element && element !== dialog; element = element.parentElement)
        if (element.parentElement === dialog) panel = element
    }
    const bounds = panel.getBoundingClientRect()
    const margin = 12 // the menu's 4 px gap plus breathing room from the dialog edge
    const below = bounds.bottom - trigger.bottom - margin
    const above = trigger.top - bounds.top - margin
    if (below >= listMaxHeight || below >= above) return { side: 'bottom', maxHeight: Math.max(96, Math.min(listMaxHeight, below)) }
    return { side: 'top', maxHeight: Math.max(96, Math.min(listMaxHeight, above)) }
  }

  const close = () => {
    setOpen(false)
    triggerRef.current?.focus()
  }

  const onListKeyDown = (event: KeyboardEvent<HTMLDivElement>) => {
    if (event.key === 'Escape') {
      event.preventDefault()
      close()
      return
    }
    if (event.key === 'Tab') {
      close()
      return
    }
    if (!['ArrowDown', 'ArrowUp', 'Home', 'End'].includes(event.key)) return
    event.preventDefault()
    const enabled = options.flatMap((option, index) => option.disabled ? [] : [index])
    if (enabled.length === 0) return
    if (event.key === 'Home') setFocusIndex(enabled[0])
    else if (event.key === 'End') setFocusIndex(enabled[enabled.length - 1])
    else {
      const current = enabled.indexOf(focusIndex)
      const direction = event.key === 'ArrowDown' ? 1 : -1
      setFocusIndex(current < 0 ? enabled[direction > 0 ? 0 : enabled.length - 1]
        : enabled[(current + direction + enabled.length) % enabled.length])
    }
  }

  // Measuring forces a layout, so a closed picker measures nothing; a closing one keeps the width it had.
  if (open) triggerWidth.current = triggerRef.current?.getBoundingClientRect().width

  return (
    <div ref={rootRef} className="relative">
      <button
        ref={triggerRef}
        id={id}
        type="button"
        role="combobox"
        title={label}
        aria-label={label}
        aria-describedby={describedBy}
        aria-controls={listId}
        aria-expanded={open}
        aria-haspopup="listbox"
        disabled={disabled}
        onClick={() => {
          if (!open) setPlacement(listPlacement())
          setOpen((current) => !current)
        }}
        onKeyDown={(event) => {
          if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
            event.preventDefault()
            if (!open) setPlacement(listPlacement())
            setOpen(true)
          }
        }}
        className="uam-menu-select__trigger flex w-full items-center justify-between gap-2 rounded-md px-3 py-2 text-left text-sm"
      >
        <span className="flex min-w-0 items-center gap-2 truncate">
          {selected?.icon && <span data-menu-select-icon aria-hidden className="shrink-0">{selected.icon}</span>}
          <span className="truncate" style={selected ? undefined : { color: 'var(--text-2)' }}>{selected?.label ?? placeholder ?? value}</span>
        </span>
        <ChevronDown className={open ? 'uam-menu-select__chevron is-open' : 'uam-menu-select__chevron'} size={14} aria-hidden />
      </button>
      <ViewportMenu
          open={open}
          ref={listRef}
          anchorRef={triggerRef}
          side={placement.side}
          id={listId}
          role="listbox"
          aria-label={label}
          onKeyDown={onListKeyDown}
          className="rounded-md p-1"
          style={{ minWidth: triggerWidth.current, width: matchTriggerWidth ? triggerWidth.current : undefined, maxHeight: placement.maxHeight, background: 'var(--surface)', border: '1px solid var(--border-bright)', boxShadow: 'var(--elev-3)' }}
        >
          {listHeader && <div role="note" className="sticky -top-1 z-[1] px-2 pb-1.5 pt-1 text-xs" style={{ color: 'var(--text-2)', background: 'var(--surface)', borderBottom: '1px solid var(--border)' }}>{listHeader}</div>}
          {options.map((option, index) => [
            option.group && option.group !== options[index - 1]?.group && <div key={`group:${option.group}`} role="presentation" className="px-2 pb-1 pt-2 text-[10px] font-semibold uppercase tracking-wider" style={{ color: 'var(--text-3)' }}>{option.group}</div>,
            <button
              key={option.value}
              ref={(element) => { optionRefs.current[index] = element }}
              type="button"
              role="option"
              aria-selected={option.value === value}
              disabled={option.disabled}
              onMouseEnter={() => { if (!option.disabled) setFocusIndex(index) }}
              onClick={() => {
                if (option.disabled) return
                onChange(option.value)
                close()
              }}
              className={`uam-menu-select__option flex w-full items-start gap-2 rounded px-2 py-2 text-left text-sm${option.value === value ? ' is-selected' : ''}`}
            >
              {option.icon && <span data-menu-select-icon aria-hidden className="mt-0.5 shrink-0">{option.icon}</span>}
              <span className="min-w-0 flex-1" style={matchTriggerWidth ? { overflowWrap: 'anywhere' } : undefined}>
                {option.badge
                  ? <span className="flex min-w-0 items-center gap-2"><span className="min-w-0">{option.label}</span><Badge>{option.badge}</Badge></span>
                  : <span className="block">{option.label}</span>}
                {option.description && <span className="block text-[11px]" style={{ color: 'var(--text-3)' }}>{option.description}</span>}
              </span>
              <Check size={13} aria-hidden className="mt-0.5 shrink-0" style={{ opacity: option.value === value ? 1 : 0 }} />
            </button>,
          ])}
        </ViewportMenu>
    </div>
  )
}
