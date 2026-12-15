import { GitMerge } from 'lucide-react'

/** An uncommitted SVN merge records itself as a property change (svn:mergeinfo) on the working copy's root. The commit panel
 * and the chat's changes card show that row the same way: a merge mark instead of a content letter, a short name that fits
 * narrow panels, and the property name instead of line counts. */
export const MERGE_TRACKING_NAME = 'Merge tracking'
export const MERGE_TRACKING_PROPERTY = 'svn:mergeinfo'
export const MERGE_TRACKING_LABEL = 'Review the merge-tracking property change (svn:mergeinfo) on the working copy root'
export const MERGE_TRACKING_DESCRIPTION = 'Merge-tracking property change on the working copy root; no lines to count.'

/** True for the root row of a working copy whose SVN merge is not committed yet. */
export function isSvnMergeTrackingRow(status: { activeVcsType?: string; mergeInProgress?: boolean } | null | undefined, path: string): boolean {
  return Boolean(status && status.activeVcsType === 'svn' && status.mergeInProgress === true && path === '.')
}

/** The row's status mark: the merge icon, so it does not read as a content edit (`M`). Decorative; the row's label says it. */
export function MergeTrackingMark({ size = 12 }: { size?: number }) {
  return <GitMerge size={size} aria-hidden data-merge-tracking-mark="" style={{ color: 'var(--info)', display: 'inline-block', verticalAlign: 'middle' }} />
}
