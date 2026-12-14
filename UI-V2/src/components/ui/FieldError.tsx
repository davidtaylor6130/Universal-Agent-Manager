import type { HTMLAttributes, ReactNode } from 'react'
import { CircleAlert } from 'lucide-react'
import { cx } from './cx'

export interface FieldErrorProps extends Omit<HTMLAttributes<HTMLSpanElement>, 'role' | 'children'> {
  children?: ReactNode
}

/**
 * Inline error text beside or under the control it belongs to (a field, a row, a form's actions): a circle alert
 * and the message in the error colour, announced as an alert. Renders nothing without a message. Give it an `id`
 * and point the control's aria-describedby at it. A problem that is not tied to one control uses Notice.
 */
export function FieldError({ children, className, ...rest }: FieldErrorProps) {
  if (children == null || children === false || children === '') return null
  return (
    <span role="alert" className={cx('uam-field-error', className)} {...rest}>
      <CircleAlert size={12} className="uam-field-error__icon" aria-hidden />
      <span className="min-w-0">{children}</span>
    </span>
  )
}
