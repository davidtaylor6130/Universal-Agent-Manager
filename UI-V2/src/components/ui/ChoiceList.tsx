import { useId } from 'react'
import { cx } from './cx'
import './choice-list.css'

export interface ChoiceListOption<Value extends string> {
  value: Value
  label: string
  /** One plain line that says what the choice does; read as the option's description. */
  description?: string
  disabled?: boolean
}

/** One open choice: a tick box, its name and a short explanation. Native inputs keep the arrow keys, Space and Tab working. */
export function ChoiceRow({ type, name, label, description, checked, disabled, onChange }: {
  type: 'radio' | 'checkbox'
  name?: string
  label: string
  description?: string
  checked: boolean
  disabled?: boolean
  onChange: (checked: boolean) => void
}) {
  const descriptionId = useId()
  return (
    <label className="uam-choice">
      <input type={type} name={name} aria-label={label} aria-describedby={description ? descriptionId : undefined} checked={checked} disabled={disabled} onChange={(event) => onChange(event.currentTarget.checked)} />
      <span className="min-w-0">
        <span className="uam-choice__label">{label}</span>
        {description && <span id={descriptionId} className="uam-choice__detail">{description}</span>}
      </span>
    </label>
  )
}

/** One choice from a few, with every option and its explanation on screen. Use MenuSelect in dense rows and SegmentedControl for short labels alone. */
export function ChoiceList<Value extends string>({ label, describedBy, options, value, disabled, card, onChange }: {
  label: string
  describedBy?: string
  options: ChoiceListOption<Value>[]
  /** An empty or unlisted value leaves every option unselected, unless an option has that value. */
  value: Value | ''
  disabled?: boolean
  /** One bordered column instead of the two-column grid. */
  card?: boolean
  onChange: (value: Value) => void
}) {
  const name = useId()
  return (
    <div role="radiogroup" aria-label={label} aria-describedby={describedBy} className={cx('uam-choices', card && 'uam-choices--card')}>
      {options.map((option) => <ChoiceRow key={option.value} type="radio" name={name} label={option.label} description={option.description}
        checked={option.value === value} disabled={disabled || option.disabled} onChange={() => onChange(option.value)} />)}
    </div>
  )
}
