import { Merge } from 'lucide-react'

/** An uncommitted SVN merge records itself as a property change (svn:mergeinfo) on the working copy's root. The commit panel
 * and the chat's changes card show that row the same way: a merge mark instead of a content letter, a short name that fits
 * narrow panels, and the property name instead of line counts. */
export const MERGE_TRACKING_NAME = 'Merge tracking'
export const MERGE_TRACKING_PROPERTY = 'svn:mergeinfo'
export const MERGE_TRACKING_LABEL = 'Review the merge-tracking property change (svn:mergeinfo) on the working copy root'
/** Adds what the label does not say: what the property records and when it leaves the list. */
export const MERGE_TRACKING_DESCRIPTION = 'Records which revisions this merge brings in. It is committed with the merge, or removed by Abort merge.'
/** Tooltip for the row, in place of its path (`.`). */
export const MERGE_TRACKING_TOOLTIP = 'Merge tracking (svn:mergeinfo)'
/** Stands in for the line counts: the change is to a property, so there are no lines. */
export const MERGE_TRACKING_STAT = 'property'

/** True for the root row of a working copy whose SVN merge is not committed yet. */
export function isSvnMergeTrackingRow(status: { activeVcsType?: string; mergeInProgress?: boolean } | null | undefined, path: string): boolean {
  return Boolean(status && status.activeVcsType === 'svn' && status.mergeInProgress === true && path === '.')
}

/** The row's status mark: a merge icon, so it does not read as a content edit (`M`). It differs from the Resolve button's
 * GitMerge icon that sits beside conflict rows. Decorative; the row's label says it. */
export function MergeTrackingMark({ size = 12 }: { size?: number }) {
  return <Merge size={size} aria-hidden data-merge-tracking-mark="" style={{ color: 'var(--info)', display: 'inline-block', verticalAlign: 'middle' }} />
}
