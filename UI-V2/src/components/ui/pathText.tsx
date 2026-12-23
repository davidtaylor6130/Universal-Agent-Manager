import { Fragment } from 'react'
import type { ReactNode } from 'react'

/** Text with a line-break opportunity after each `/` or `\\`, so a path wraps at its separators rather than mid-name. */
export function pathText(text: string): ReactNode {
  return text.split(/(?<=[/\\])/).map((part, index) => <Fragment key={index}>{index > 0 && <wbr />}{part}</Fragment>)
}
