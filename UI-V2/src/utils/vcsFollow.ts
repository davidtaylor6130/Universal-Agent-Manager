import type { VcsFollow, VcsStorageSettings } from '../store/cpp/types'

type FollowSettings = Pick<VcsStorageSettings, 'vcsWorkspaceChoices' | 'svnGitMirrorWorkspaces'>

export const VCS_FOLLOW_LABELS: Record<VcsFollow, string> = { git: 'Git', svn: 'SVN', 'svn-git': 'SVN through Git' }

function folderKey(directory: string): string {
  const key = directory.replace(/\\/g, '/').replace(/(.)\/+$/, '$1')
  // Windows folders compare without case, as native does.
  return /^[a-z]:|^\/\//i.test(key) ? key.toLowerCase() : key
}

export function sameFolder(a: string, b: string): boolean { return folderKey(a) === folderKey(b) }

export function isInside(directory: string, parent: string): boolean {
  const root = folderKey(parent)
  return sameFolder(directory, parent) || folderKey(directory).startsWith(root.endsWith('/') ? root : `${root}/`)
}

/** Remembers one system for a working copy. SVN through Git and a plain choice exclude each other, so no screen shows both. */
export function withVcsFollow(settings: FollowSettings, executionHostId: string, directory: string, follow: VcsFollow): FollowSettings {
  const vcsWorkspaceChoices = settings.vcsWorkspaceChoices.filter((choice) => choice.executionHostId !== executionHostId || !sameFolder(choice.directory, directory))
  if (follow === 'svn-git') return withSvnThroughGit({ ...settings, vcsWorkspaceChoices }, directory, true)
  return {
    vcsWorkspaceChoices: [...vcsWorkspaceChoices, { executionHostId, directory, vcsType: follow }],
    svnGitMirrorWorkspaces: executionHostId === 'local' ? settings.svnGitMirrorWorkspaces.filter((workspace) => !isInside(workspace, directory)) : settings.svnGitMirrorWorkspaces,
  }
}

/** Turns SVN through Git on or off for a folder on this computer. A plain choice for the working copy around it would win, so it goes. */
export function withSvnThroughGit(settings: FollowSettings, directory: string, on: boolean): FollowSettings {
  // A saved folder covers the folders inside it, so turning one of those off removes the saved one.
  if (!on) return { ...settings, svnGitMirrorWorkspaces: settings.svnGitMirrorWorkspaces.filter((workspace) => !isInside(directory, workspace)) }
  const others = settings.svnGitMirrorWorkspaces.filter((workspace) => !sameFolder(workspace, directory))
  return {
    vcsWorkspaceChoices: settings.vcsWorkspaceChoices.filter((choice) => choice.executionHostId !== 'local' || !isInside(directory, choice.directory)),
    svnGitMirrorWorkspaces: [...others, directory],
  }
}
