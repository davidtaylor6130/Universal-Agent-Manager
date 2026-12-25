import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { beforeEach, describe, expect, it, vi } from 'vitest'
import { useAppStore } from '../../store/useAppStore'
import { NewChatModal } from './NewChatModal'
import * as modelOptions from '../chat/modelOptions'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

const originalDiscoverProviderModels = useAppStore.getState().discoverProviderModels
const originalListRemoteDirectories = useAppStore.getState().listRemoteDirectories
const originalSetNewChatModalOpen = useAppStore.getState().setNewChatModalOpen
const originalAddSession = useAppStore.getState().addSession

/** The field a visible <label> names (so the lookup also proves the label is associated), else an aria-labelled input. */
const labelledInput = (text: string) => {
  const label = Array.from(document.body.querySelectorAll('label')).find((item) => item.textContent?.trim() === text)
  return (label ? document.getElementById(label.htmlFor) : document.body.querySelector(`input[aria-label="${text}"]`)) as HTMLInputElement | null
}

describe('NewChatModal', () => {
  beforeEach(() => {
	delete window.cefQuery
    useAppStore.setState({
      folders: [{ id: 'project', name: 'Project', parentId: null, directory: '/tmp/project', isExpanded: true, createdAt: new Date() }],
      providers: [
        { id: 'gemini-cli', name: 'Gemini CLI', shortName: 'Gemini', color: '#8ab4ff', description: '' },
        { id: 'codex-cli', name: 'Codex CLI', shortName: 'Codex', color: '#22c55e', description: '' },
      ],
      defaultNewChatProviderId: 'gemini-cli',
      providerChatDefaults: {},
      hostScopedSettingsValues: {},
      newChatFolderId: 'project',
      newChatWorktreeContext: null,
      gitEnabled: false,
      // SVN listing has its own cases below; the others count only Git context reads.
      svnEnabled: false,
      gitAutoWorktree: false,
      gitDefaultBaseBranch: '',
      resourceCollections: [],
	  sessions: [],
	  acpBindingBySessionId: {},
      providerModelCatalogs: [],
      cliVersionManager: { providers: [] },
      providerAvailability: [],
      discoverProviderModels: originalDiscoverProviderModels,
      listRemoteDirectories: originalListRemoteDirectories,
      executionRouting: { enabled: false, hosts: [] },
      executionHosts: [
        { id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: 'macos', architecture: 'arm64', lastSeenAt: '' },
      ],
    })
  })

  it.each(['removed', 'detached', 'read-failure', 'unchanged', 'pending-create'].flatMap((result) =>
    ['feature/base', 'Current branch (dev)'].map((choice) => ({ result, choice }))))(
    'reconciles a refreshed starting branch with the real creation payload: $choice / $result', async ({ result, choice }) => {
      const requests: Array<{ action: string; payload: Record<string, unknown> }> = []
      const context = { vcs: 'git', currentBranch: 'dev', currentCommit: 'a'.repeat(40), detached: false, localBranches: [{ name: 'main', commit: 'a'.repeat(40) }, { name: 'feature/base', commit: 'b'.repeat(40) }, { name: 'dev', commit: 'a'.repeat(40) }] }
      let finishRefresh!: () => void
      let reads = 0
      window.cefQuery = ({ request, onSuccess, onFailure }) => {
        const query = JSON.parse(request)
        requests.push(query)
        if (query.action !== 'getWorkspaceVcsContext') { onSuccess(JSON.stringify({ chatId: 'created-fixture' })); return }
        reads += 1
        if (reads === 1) { onSuccess(JSON.stringify(context)); return }
        finishRefresh = () => {
          if (result === 'read-failure') onFailure(409, 'Branches are unavailable.')
          else onSuccess(JSON.stringify(result === 'detached'
            ? { vcs: 'git', currentBranch: '', detached: true }
            : { ...context, localBranches: result === 'removed' ? context.localBranches.filter((branch) => branch.name !== 'feature/base') : context.localBranches }))
        }
      }
      useAppStore.setState({ addSession: originalAddSession, gitEnabled: true, gitAutoWorktree: true, gitDefaultBaseBranch: 'main', isNewChatModalOpen: true })
      const foldersBefore = useAppStore.getState().folders
      const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host)
      const button = (label: string) => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent?.startsWith(label))!
      const trigger = () => document.body.querySelector<HTMLButtonElement>('[aria-label="Starting branch"]')!
      try {
        await act(async () => root.render(<NewChatModal />))
        act(() => trigger().click())
        act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((entry) => entry.textContent?.startsWith(choice))!.click())
        const refresh = button('Refresh branches')
        refresh.focus()
        act(() => refresh.click())
        expect(trigger().disabled).toBe(true)
        expect(trigger().textContent).toContain(choice)
        expect(document.activeElement).toBe(refresh)
        if (result !== 'pending-create') await act(async () => finishRefresh())
        const keepsChoice = result === 'unchanged' || result === 'pending-create' || result === 'read-failure' || (result === 'removed' && choice !== 'feature/base')
        expect(trigger().textContent).toContain(keepsChoice ? choice : 'Use default (main)')
        expect(document.activeElement).toBe(refresh)
        expect(requests.map((query) => query.action)).toEqual(Array(2).fill('getWorkspaceVcsContext'))
        await act(async () => button('Create chat').click())
        const payload = requests.at(-1)!.payload
        expect(requests.map((query) => query.action)).toEqual([...Array(2).fill('getWorkspaceVcsContext'), 'createSession'])
        expect(payload).toMatchObject({ folderId: 'project', providerId: 'gemini-cli' })
        if (keepsChoice) expect(payload).toMatchObject({ gitBaseBranch: choice === 'feature/base' ? choice : '', workspaceDirectory: '/tmp/project' })
        else expect(payload).not.toHaveProperty('gitBaseBranch')
        expect(payload).not.toHaveProperty('sourceChatId')
        expect(useAppStore.getState().folders).toBe(foldersBefore)
        expect(useAppStore.getState().gitDefaultBaseBranch).toBe('main')
      } finally { act(() => root.unmount()); host.remove(); delete window.cefQuery }
    },
  )

  it.each(['chosen', 'unreadable'] as const)('keeps Create chat off with its reason until Git or SVN is chosen, and never stuck when the next read is %s', async (next) => {
    const conflict = { directory: '/tmp/project', gitPath: '/tmp/project/.git', svnPath: '/tmp/project/.svn' }
    let reads = 0
    const addSession = vi.fn(async () => true)
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      if (JSON.parse(request).action !== 'getWorkspaceVcsContext') { onSuccess('{}'); return 1 }
      reads += 1
      if (reads === 1) onSuccess(JSON.stringify({ vcs: '', conflict: { ...conflict, follow: '' } }))
      else if (next === 'unreadable') onFailure(409, 'Branches are unavailable.')
      else onSuccess(JSON.stringify({ vcs: 'svn', conflict: { ...conflict, follow: 'svn' } }))
      return 1
    }
    useAppStore.setState({ gitEnabled: true, svnEnabled: true, gitAutoWorktree: true, vcsWorkspaceChoices: [], svnGitMirrorWorkspaces: [], isNewChatModalOpen: true, addSession: addSession as never })
    const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host)
    const button = (label: string) => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === label || (label !== 'Choose' && entry.textContent?.startsWith(label)))!
    try {
      await act(async () => root.render(<NewChatModal />))
      expect(document.getElementById('new-chat-create-blocked')?.textContent).toBe('Choose Git or SVN first.')
      await act(async () => button('Create chat').click())
      expect(addSession).not.toHaveBeenCalled()
      await act(async () => button('Choose').click())
      await act(async () => document.body.querySelector<HTMLButtonElement>('[data-follow="svn"]')!.click())
      expect(document.getElementById('new-chat-create-blocked')).toBeNull()
      await act(async () => button('Create chat').click())
      expect(addSession).toHaveBeenCalledOnce()
    } finally { act(() => root.unmount()); host.remove(); delete window.cefQuery; useAppStore.setState({ vcsWorkspaceChoices: [] }) }
  })

  it.each(['feature/base', 'Current branch (dev)', 'Use default (main)'])(
    'passes %s through the real creation store while deferring provider and worktree work', async (choice) => {
      const requests: Array<{ action: string; payload: Record<string, unknown> }> = []
      window.cefQuery = ({ request, onSuccess }) => {
        const query = JSON.parse(request)
        requests.push(query)
        onSuccess(JSON.stringify(query.action === 'getWorkspaceVcsContext'
          ? { vcs: 'git', currentBranch: 'dev', currentCommit: 'a'.repeat(40), detached: false, localBranches: [{ name: 'main', commit: 'a'.repeat(40) }, { name: 'feature/base', commit: 'b'.repeat(40) }, { name: 'dev', commit: 'a'.repeat(40) }] }
          : { chatId: 'created-fixture' }))
      }
      useAppStore.setState({ addSession: originalAddSession, gitEnabled: true, gitAutoWorktree: true, gitDefaultBaseBranch: 'main', isNewChatModalOpen: true })
      const foldersBefore = useAppStore.getState().folders
      const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host)
      try {
        await act(async () => root.render(<NewChatModal />))
        act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Starting branch"]')!.click())
        act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((option) => option.textContent?.startsWith(choice))!.click())
        expect(requests.map((request) => request.action)).toEqual(['getWorkspaceVcsContext'])
        // A provider change retains the workspace-scoped base choice.
        act(() => useAppStore.setState((state) => ({ providers: state.providers.filter((provider) => provider.id === 'codex-cli') })))
        await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!.click())
        expect(requests.map((request) => request.action)).toEqual(['getWorkspaceVcsContext', 'createSession'])
        const payload = requests[1].payload
        expect(payload).toMatchObject({ title: 'New chat', folderId: 'project', providerId: 'codex-cli' })
        if (choice === 'Use default (main)') expect(payload).not.toHaveProperty('gitBaseBranch')
        else {
          expect(payload.gitBaseBranch).toBe(choice === 'feature/base' ? 'feature/base' : '')
          expect(payload.workspaceDirectory).toBe('/tmp/project')
        }
        expect(payload).not.toHaveProperty('sourceChatId')
        expect(useAppStore.getState().folders).toBe(foldersBefore)
        expect(useAppStore.getState().gitDefaultBaseBranch).toBe('main')
        expect(useAppStore.getState().isNewChatModalOpen).toBe(false)
      } finally { act(() => root.unmount()); host.remove(); delete window.cefQuery }
    },
  )

  it.each(['feature/base', 'Current branch (dev)', 'Use default (main)'])(
    'creates in the chosen workspace with starting branch choice %s and no repository mutation', async (choice) => {
      const addSession = vi.fn().mockResolvedValue(false)
      const requests: Array<{ action: string; payload: unknown }> = []
      window.cefQuery = ({ request, onSuccess }) => {
        requests.push(JSON.parse(request))
        onSuccess(JSON.stringify({ vcs: 'git', currentBranch: 'dev', currentCommit: 'a'.repeat(40), detached: false, localBranches: [{ name: 'main', commit: 'a'.repeat(40) }, { name: 'feature/base', commit: 'b'.repeat(40) }, { name: 'dev', commit: 'a'.repeat(40) }] }))
      }
      useAppStore.setState({ addSession, gitEnabled: true, gitAutoWorktree: true, gitDefaultBaseBranch: 'main' })
      const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host)
      try {
        await act(async () => root.render(<NewChatModal />))
        act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Starting branch"]')!.click())
        act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((option) => option.textContent?.startsWith(choice))!.click())
        expect(addSession).not.toHaveBeenCalled()
        expect(requests).toEqual([expect.objectContaining({ action: 'getWorkspaceVcsContext', payload: { folderId: 'project' } })])
        await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!.click())
        const expected = ['New chat', 'project', 'gemini-cli', '', '', 'chat']
        if (choice !== 'Use default (main)') expected.push('local', '', 'explicit')
        expect(addSession.mock.calls[0].slice(0, expected.length)).toEqual(expected)
        if (choice === 'Use default (main)') expect(addSession.mock.calls[0]).toHaveLength(6)
        else expect(addSession.mock.calls[0][9]).toEqual({ gitBaseBranch: choice === 'feature/base' ? 'feature/base' : '' })
        expect(useAppStore.getState().folders[0].directory).toBe('/tmp/project')
        expect(useAppStore.getState().gitDefaultBaseBranch).toBe('main')
      } finally { act(() => root.unmount()); host.remove(); delete window.cefQuery }
    },
  )

  it.each(['directory', 'folder', 'git-disabled', 'isolation-disabled'])(
    'drops a prior starting branch when the workspace or eligibility changes: %s', async (change) => {
      const addSession = vi.fn().mockResolvedValue(false)
      const requests: Array<{ action: string; payload: unknown }> = []
      window.cefQuery = ({ request, onSuccess }) => {
        requests.push(JSON.parse(request))
        onSuccess(JSON.stringify({ vcs: 'git', currentBranch: 'main', currentCommit: 'a'.repeat(40), detached: false, localBranches: [{ name: 'main', commit: 'a'.repeat(40) }, { name: 'feature/base', commit: 'b'.repeat(40) }] }))
      }
      useAppStore.setState({ addSession, gitEnabled: true, gitAutoWorktree: true })
      const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host)
      try {
        await act(async () => root.render(<NewChatModal />))
        act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Starting branch"]')!.click())
        act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((option) => option.textContent === 'feature/base')!.click())
        await act(async () => {
          if (change === 'git-disabled') useAppStore.setState({ gitEnabled: false })
          else if (change === 'isolation-disabled') useAppStore.setState({ gitAutoWorktree: false })
          else useAppStore.setState((state) => ({ folders: state.folders.map((folder) => ({ ...folder, id: change === 'folder' ? 'other' : folder.id, directory: '/tmp/other' })) }))
        })
        await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!.click())
        expect(addSession.mock.calls[0]).toHaveLength(6)
        expect(addSession.mock.calls[0][1]).toBe(change === 'folder' ? 'other' : 'project')
        expect(requests.every((request) => request.action === 'getWorkspaceVcsContext')).toBe(true)
      } finally { act(() => root.unmount()); host.remove(); delete window.cefQuery }
    },
  )

  it('creates an SVN chat with its chosen starting branch, even where Git offers no base', async () => {
    const addSession = vi.fn().mockResolvedValue(false)
    const context = { directory: '/tmp/project', url: 'file:///repo/trunk', repository: 'file:///repo', uuid: 'u', revision: '5', parent: '', repositoryRevision: '' }
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request)
      onSuccess(JSON.stringify(parsed.action !== 'listChatBranches' ? {}
        : parsed.payload.svnParent === '' ? { vcsType: 'svn', branches: [], svnContext: context, svnBranchLocations: { branches: '^/branches', mainLine: '^/trunk' } }
        : { vcsType: 'svn', svnContext: { ...context, parent: '^/branches', repositoryRevision: '9' }, branches: [{ name: 'newest', path: '^/branches/newest', current: false, revision: '9' }, { name: 'trunk', path: '^/trunk', current: true, revision: '4' }] }))
    }
    useAppStore.setState({ addSession, svnEnabled: true })
    const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host)
    try {
      await act(async () => root.render(<NewChatModal />))
      act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Starting branch"]')!.click())
      act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((option) => option.textContent?.startsWith('newest'))!.click())
      await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!.click())
      expect(addSession.mock.calls[0].slice(6)).toEqual(['local', '', 'explicit', { svnBranch: { path: '^/branches/newest', context: { ...context, parent: '^/branches', repositoryRevision: '9' } }, onSvnSwitch: expect.any(Function) }])
      // Nothing can be stopped until the chat exists; then its long switch can.
      let created!: (value: boolean) => void
      addSession.mockImplementationOnce(() => new Promise((resolve) => { created = resolve }))
      const footer = (label: string) => Array.from(document.body.querySelectorAll<HTMLButtonElement>('footer button')).find((button) => button.textContent === label)
      act(() => footer('Create chat')!.click())
      expect(footer('Cancel')!.disabled).toBe(true)
      act(() => addSession.mock.calls[1][9].onSvnSwitch('new-chat'))
      const requests: unknown[] = []
      window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request)); onSuccess('{}') }
      act(() => footer('Stop switching')!.click())
      expect(requests).toEqual([expect.objectContaining({ action: 'cancelVcsRequest', payload: { requestId: 'switch:new-chat' } })])
      await act(async () => created(true))
    } finally { act(() => root.unmount()); host.remove(); delete window.cefQuery }
  })

  it.each(['detached', 'unborn', 'plain', 'svn'])(
    'keeps inherited creation available without an override for %s workspaces', async (vcs) => {
      const addSession = vi.fn().mockResolvedValue(false)
      window.cefQuery = ({ onSuccess, onFailure }) => {
        if (vcs === 'unborn') { onFailure(409, 'Could not read local Git branches.'); return }
        onSuccess(JSON.stringify(vcs === 'detached' ? { vcs: 'git', currentBranch: '', detached: true } : { vcs: vcs === 'plain' ? '' : 'svn' }))
      }
      useAppStore.setState({ addSession, gitEnabled: true, gitAutoWorktree: true })
      const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host)
      try {
        await act(async () => root.render(<NewChatModal />))
        expect(document.body.querySelector<HTMLButtonElement>('[aria-label="Starting branch"]')!.disabled).toBe(true)
        const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
        expect(create.disabled).toBe(false)
        await act(async () => create.click())
        expect(addSession).toHaveBeenCalledWith('New chat', 'project', 'gemini-cli', '', '', 'chat')
      } finally { act(() => root.unmount()); host.remove(); delete window.cefQuery }
    },
  )

  it('ignores the old folder discovery after the selected workspace changes', async () => {
    let oldReply!: (value: string) => void
    const addSession = vi.fn().mockResolvedValue(false)
    window.cefQuery = ({ request, onSuccess }) => {
      if (JSON.parse(request).payload.folderId === 'project') { oldReply = onSuccess; return }
      onSuccess(JSON.stringify({ vcs: 'git', currentBranch: 'other-main', currentCommit: 'a'.repeat(40), detached: false, localBranches: [{ name: 'other-main', commit: 'a'.repeat(40) }] }))
    }
    useAppStore.setState({ addSession, gitEnabled: true, gitAutoWorktree: true })
    const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      await act(async () => useAppStore.setState((state) => ({ folders: state.folders.map((folder) => ({ ...folder, id: 'other', directory: '/tmp/other' })) })))
      await act(async () => oldReply(JSON.stringify({ vcs: 'git', currentBranch: 'obsolete', currentCommit: 'b'.repeat(40), detached: false, localBranches: [{ name: 'obsolete', commit: 'b'.repeat(40) }] })))
      act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Starting branch"]')!.click())
      expect(document.body.querySelector('[role="listbox"]')?.textContent).toContain('other-main')
      expect(document.body.querySelector('[role="listbox"]')?.textContent).not.toContain('obsolete')
      act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((option) => option.textContent === 'other-main')!.click())
      await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!.click())
      expect(addSession.mock.calls[0][1]).toBe('other')
      expect(addSession.mock.calls[0][9]).toEqual({ gitBaseBranch: 'other-main' })
    } finally { act(() => root.unmount()); host.remove(); delete window.cefQuery }
  })

  it('does not discover models on opening or reopening the new chat picker', async () => {
    const discoverProviderModels = vi.fn().mockResolvedValue(true)
    useAppStore.setState({ discoverProviderModels })
    const host = document.createElement('div')
    document.body.appendChild(host)
    let root = createRoot(host)
    try {
      await act(async () => { root.render(<NewChatModal />) })
      act(() => root.unmount())
      root = createRoot(host)
      await act(async () => { root.render(<NewChatModal />) })
      expect(discoverProviderModels).not.toHaveBeenCalled()
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('keeps cached models and live config without live selection, tolerates legacy bindings, and refreshes independently', async () => {
    const optionsSpy = vi.spyOn(modelOptions, 'buildModelOptions')
    const discoverProviderModels = vi.fn().mockResolvedValue(true)
    useAppStore.setState({ discoverProviderModels })
    useAppStore.setState({
      sessions: [{ id: 'active', name: 'Active', providerId: 'gemini-cli', folderId: 'project', workspaceDirectory: '/tmp/project', viewMode: 'chat', createdAt: new Date(), updatedAt: new Date() }],
      acpBindingBySessionId: { active: {
        sessionId: 'active-native', threadId: '', providerId: 'gemini-cli', protocolKind: 'gemini-acp',
        running: true, lifecycleState: 'ready', processing: true, processingStartedAtMs: null,
        readySinceLastSelect: false, lastError: '', recentStderr: '', lastExitCode: null,
        diagnostics: [], toolCalls: [], planEntries: [], availableModes: [], currentModeId: 'default',
        availableModels: [], currentModelId: 'cached-model', configOptions: [{ id: 'model', name: 'Model', description: '', category: 'model', currentValue: 'live-config', options: [{ value: 'live-config', name: 'Live Config', description: '' }] }], turnEvents: [], turnUserMessageIndex: -1,
        turnAssistantMessageIndex: -1, turnSerial: 0, pendingPermission: null, pendingUserInput: null,
        agentInfo: null, modelsLoading: false, modelRefreshError: '',
      } },
      providerModelCatalogs: [{ providerId: 'gemini-cli', workspaceDirectory: '/tmp/project', executionHostId: 'local',
        availableModels: [{ id: 'cached-model', name: 'Cached Model', description: '' }], currentModelId: '', modelsLoading: true, modelRefreshError: '' }],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => { root.render(<NewChatModal />) })
      expect(document.body.querySelector('[data-testid="model-options"]')?.textContent).toContain('Cached Model')
      expect(document.body.textContent).toContain('Discovering models')
      expect(optionsSpy.mock.calls.filter(([, , , id]) => id === 'gemini-cli').at(-1)?.[0]).toMatchObject({ currentModelId: undefined, availableModels: [{ id: 'cached-model' }], configOptions: [{ currentValue: 'live-config' }] })
      act(() => {
        const binding = { ...useAppStore.getState().acpBindingBySessionId.active }
        Reflect.deleteProperty(binding, 'availableModels')
        useAppStore.setState((state) => ({ acpBindingBySessionId: { active: binding }, providerModelCatalogs: state.providerModelCatalogs.map((catalog) => ({ ...catalog, modelsLoading: false })) }))
      })
      expect(optionsSpy.mock.calls.filter(([, , , id]) => id === 'gemini-cli').at(-1)?.[0]?.availableModels?.[0].id).toBe('cached-model')
      await act(async () => { Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.getAttribute('aria-label') === 'Refresh models')?.click() })
      expect(discoverProviderModels).toHaveBeenCalledWith('', 'gemini-cli', '/tmp/project', 'local')
    } finally {
      optionsSpy.mockRestore()
      act(() => root.unmount())
      host.remove()
    }
  })

  it('owns independent refresh state and fresh models in the scoped catalog while a chat stays running', async () => {
    const discoverProviderModels = vi.fn().mockResolvedValue(true)
    const live = {
      sessionId: 'native', threadId: '', providerId: 'gemini-cli', protocolKind: 'gemini-acp',
      running: true, lifecycleState: 'ready' as const, processing: true, processingStartedAtMs: null,
      readySinceLastSelect: false, lastError: '', recentStderr: '', lastExitCode: null,
      diagnostics: [], toolCalls: [], planEntries: [], availableModes: [], currentModeId: 'default',
      availableModels: [{ id: 'old-model', name: 'Old Model', description: '' }], currentModelId: 'old-model',
      turnEvents: [], turnUserMessageIndex: -1, turnAssistantMessageIndex: -1, turnSerial: 0,
      pendingPermission: null, pendingUserInput: null, agentInfo: null, modelsLoading: false, modelRefreshError: '',
    }
    useAppStore.setState({
      discoverProviderModels,
      sessions: [{ id: 'active', name: 'Active', providerId: 'gemini-cli', folderId: 'project', workspaceDirectory: '/tmp/project', viewMode: 'chat', createdAt: new Date(), updatedAt: new Date() }],
      acpBindingBySessionId: { active: live },
      providerModelCatalogs: [{ providerId: 'gemini-cli', workspaceDirectory: '/tmp/project', executionHostId: 'local', currentModelId: '', availableModels: [], modelsLoading: true, modelRefreshError: '' }],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => { root.render(<NewChatModal />) })
      expect(Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.getAttribute('aria-label') === 'Discovering models…')?.disabled).toBe(true)
      act(() => useAppStore.setState((state) => ({ providerModelCatalogs: state.providerModelCatalogs.map((catalog) => ({ ...catalog, modelsLoading: false, availableModels: [{ id: 'fresh-model', name: 'Fresh Model', description: '' }] })) })))
      expect(document.body.querySelector('[data-testid="model-options"]')?.textContent).toContain('Fresh Model')
      act(() => useAppStore.setState((state) => ({ providerModelCatalogs: state.providerModelCatalogs.map((catalog) => ({ ...catalog, modelRefreshError: 'Independent discovery failed.' })) })))
      expect(document.body.querySelector('[role="alert"]')?.textContent).toContain('Independent discovery failed.')
      await act(async () => { Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Retry')?.click() })
      expect(discoverProviderModels).toHaveBeenCalledWith('', 'gemini-cli', '/tmp/project', 'local')
      expect(useAppStore.getState().acpBindingBySessionId.active).toEqual(live)
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('creates terminal-only Antigravity without requesting structured model discovery', async () => {
    const addSession = vi.fn().mockResolvedValue(true)
    const discoverProviderModels = vi.fn().mockResolvedValue(true)
    const originalAddSession = useAppStore.getState().addSession
    useAppStore.setState({
      providers: [{ id: 'antigravity-cli', name: 'Antigravity CLI', shortName: 'Antigravity', color: '', description: '', supportsCli: true, supportsStructured: false, structuredProtocol: 'none' }],
      defaultNewChatProviderId: 'antigravity-cli',
      addSession,
      discoverProviderModels,
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => { root.render(<NewChatModal />) })
      expect(document.body.textContent).toContain('Creates a terminal chat.')
      expect(document.body.textContent).not.toContain('Settings > CLI Version')
      expect(discoverProviderModels).not.toHaveBeenCalled()
      const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))
      expect(create?.disabled).toBe(false)
      await act(async () => { create?.click(); await Promise.resolve() })
      expect(addSession).toHaveBeenCalledWith('New chat', 'project', 'antigravity-cli', '', '', 'cli')
    } finally {
      act(() => root.unmount())
      host.remove()
      useAppStore.setState({ addSession: originalAddSession, discoverProviderModels: originalDiscoverProviderModels })
    }
  })

  it('keeps an actual compatibility probe failure visible for a newer unverified version', () => {
    useAppStore.setState({ cliVersionManager: { providers: [{ providerId: 'gemini-cli', installedVersion: '1.0.0', selectedVersion: '1.0.0', availableVersions: [], preferredVersion: '1.0.0', status: 'untested-newer', message: 'Newer than the verified range.', checkError: 'The executable failed its compatibility probe.', running: false, lastCommand: '', lastOutput: '' }] } })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      expect(document.body.textContent).toContain('The executable failed its compatibility probe.')
      expect(document.body.textContent).not.toContain('Newer than the verified range.')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it.each(['unknown', 'verified', 'untested', 'untested-newer', 'provider-managed'] as const)(
    'allows structured creation when provider readiness is %s',
    (status) => {
      useAppStore.setState({ cliVersionManager: { providers: [{ providerId: 'gemini-cli', installedVersion: '1.0.0', selectedVersion: '1.0.0', availableVersions: [], preferredVersion: '1.0.0', status, message: '', running: false, lastCommand: '', lastOutput: '' }] } })
      const host = document.createElement('div')
      document.body.appendChild(host)
      const root = createRoot(host)
      act(() => root.render(<NewChatModal />))
      expect(Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))?.disabled).toBe(false)
      expect(document.body.textContent).not.toContain('Check Settings > CLI Version.')
      act(() => root.unmount())
      host.remove()
    },
  )

  it.each([
    ['failed', { status: 'unavailable', installedVersion: '', message: 'Could not check Gemini CLI version.', checkError: 'Could not check Gemini CLI version.' }],
    ['in progress', { status: 'checking', installedVersion: '', message: 'Checking installed Gemini CLI version...', checkError: '', running: true }],
  ] as const)('keeps structured creation available while a version check is %s', async (_label, readiness) => {
    const addSession = vi.fn().mockResolvedValue(true)
    useAppStore.setState({ addSession, cliVersionManager: { providers: [{ providerId: 'gemini-cli', selectedVersion: '', availableVersions: [], preferredVersion: '', running: false, lastCommand: '', lastOutput: '', ...readiness }] } })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
      expect(create.disabled).toBe(false)
      expect(document.body.textContent).toContain(readiness.message)
      expect(document.body.textContent).not.toContain('Creates a terminal chat.')
      expect(document.body.querySelector('[role="alert"]')).toBeNull()
      await act(async () => create.click())
      expect(addSession).toHaveBeenCalledOnce()
      expect(addSession.mock.calls[0][5]).toBe('chat')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it.each([
    ['fails, as in a repository with no commits', () => Promise.resolve({ fail: true })],
    ['never finishes', () => new Promise(() => {})],
    ['reports a detached HEAD', () => Promise.resolve({ success: { vcs: 'git', currentBranch: '', detached: true } })],
  ] as const)('creates with the inherited base when the branch read %s', async (_label, outcome) => {
    const requests: Array<{ action: string; payload: Record<string, unknown> }> = []
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const query = JSON.parse(request)
      requests.push(query)
      if (query.action !== 'getWorkspaceVcsContext') { onSuccess(JSON.stringify({ chatId: 'created-fixture' })); return }
      void outcome().then((result) => {
        const settled = result as { fail?: boolean; success?: unknown }
        if (settled.fail) onFailure(409, 'Could not read local Git branches.')
        else onSuccess(JSON.stringify(settled.success))
      })
    }
    useAppStore.setState({ addSession: originalAddSession, gitEnabled: true, gitAutoWorktree: true, gitDefaultBaseBranch: 'main', isNewChatModalOpen: true })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<NewChatModal />))
      expect(document.body.querySelector('[role="alert"]')).toBeNull()
      expect(document.body.textContent).not.toContain('Retry branches')
      expect(document.body.textContent).not.toContain('Could not read')
      const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
      expect(create.disabled).toBe(false)
      await act(async () => create.click())
      const payload = requests.find((query) => query.action === 'createSession')!.payload
      expect(payload).toMatchObject({ folderId: 'project' })
      expect(payload).not.toHaveProperty('gitBaseBranch')
    } finally {
      act(() => root.unmount())
      host.remove()
      delete window.cefQuery
    }
  })

  it('names the capability, not an informational failed check, when the provider cannot create here', () => {
    useAppStore.setState({
      providers: [{ id: 'gemini-cli', name: 'Gemini CLI', shortName: 'Gemini', color: '#8ab4ff', description: '', supportsStructured: false, supportsCli: false }],
      cliVersionManager: { providers: [{ providerId: 'gemini-cli', installedVersion: '', selectedVersion: '', availableVersions: [], preferredVersion: '', status: 'unavailable', message: 'Could not check Gemini CLI version.', checkError: 'Could not check Gemini CLI version.', running: false, lastCommand: '', lastOutput: '' }] },
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
      expect(create.getAttribute('aria-disabled')).toBe('true')
      expect(document.getElementById('new-chat-create-blocked')?.textContent).toBe('This provider does not support terminal chat. Choose another provider or check Settings.')
      expect(document.body.textContent).not.toContain('Could not check')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('reports an install in progress, not the failed check before it', () => {
    useAppStore.setState({ cliVersionManager: { providers: [{ providerId: 'gemini-cli', installedVersion: '', selectedVersion: '', availableVersions: [], preferredVersion: '', status: 'installing', message: 'Could not check Gemini CLI version.', checkError: 'Could not check Gemini CLI version.', running: true, lastCommand: '', lastOutput: '' }] } })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      expect(document.body.textContent).toContain('Installing the provider CLI.')
      expect(document.body.textContent).not.toContain('Could not check')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('names the reason beside a disabled Create chat', () => {
    useAppStore.setState({ cliVersionManager: { providers: [{ providerId: 'gemini-cli', installedVersion: '', selectedVersion: '', availableVersions: [], preferredVersion: '', status: 'unavailable', message: 'Could not check Gemini CLI version.', running: false, lastCommand: '', lastOutput: '' }] } })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
      expect(create.getAttribute('aria-disabled')).toBe('true')
      const reason = document.getElementById('new-chat-create-blocked')
      expect(reason?.textContent).toContain('Gemini CLI is not installed or not on PATH. A desktop app alone is not enough. Check Settings > CLI Version.')
      expect(reason?.textContent).not.toContain('Could not check')
      expect(reason?.getAttribute('role')).toBe('alert')
      expect(Array.from(document.body.querySelectorAll('p')).filter((line) => line.textContent?.includes('not on PATH'))).toHaveLength(1)
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it.each([
    ['no workspace', () => ({ folders: [], newChatFolderId: null }), 'Choose a workspace to create this chat.', 'status'],
    ['a workspace without a folder', () => ({ folders: useAppStore.getState().folders.map((folder) => ({ ...folder, directory: '' })) }), 'This workspace has no folder. Choose another workspace.', 'status'],
    ['a missing computer', () => ({ executionHosts: [] }), 'This computer is no longer available. Choose another computer.', 'alert'],
    ['a relative remote path', () => ({
      folders: useAppStore.getState().folders.map((folder) => ({ ...folder, executionHostId: 'lab', directory: 'relative/path' })),
      executionHosts: [...useAppStore.getState().executionHosts, { id: 'lab', label: 'Home lab', transport: 'ssh' as const, sshAlias: 'home-lab', runnerStatus: 'ready' as const, runnerVersion: '0.1.0', platform: 'linux', architecture: 'arm64', lastSeenAt: '' }],
    }), 'Enter an absolute workspace path.', 'status'],
  ] as const)('names %s beside a disabled Create chat', (_label, state, expected, role) => {
    useAppStore.setState(state())
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
      expect(create.getAttribute('aria-disabled')).toBe('true')
      const reason = document.getElementById('new-chat-create-blocked')
      expect(reason?.textContent).toBe(expected)
      expect(reason?.getAttribute('role')).toBe(role)
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it.each(['installing', 'known-incompatible'] as const)(
    'identifies terminal fallback for provider readiness %s',
    async (status) => {
      const addSession = vi.fn().mockResolvedValue(false)
      useAppStore.setState({ addSession })
      useAppStore.setState({ cliVersionManager: { providers: [{ providerId: 'gemini-cli', installedVersion: '0.1.0', selectedVersion: '1.0.0', availableVersions: [{ version: '1.0.0', preferred: true }], preferredVersion: '1.0.0', status, message: 'Provider needs attention.', running: status === 'installing', lastCommand: '', lastOutput: '' }] } })
      const host = document.createElement('div')
      document.body.appendChild(host)
      const root = createRoot(host)
      act(() => root.render(<NewChatModal />))
      expect(document.body.textContent).toContain('Creates a terminal chat.')
      await act(async () => { Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!.click() })
      expect(addSession).toHaveBeenCalledWith('New chat', 'project', 'gemini-cli', '', '', 'cli')
      expect(Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))?.disabled).toBe(false)
      act(() => root.unmount())
      host.remove()
    },
  )

  it('does not launch model discovery for a provider blocked from structured creation', async () => {
    const discoverProviderModels = vi.fn().mockResolvedValue(false)
    useAppStore.setState({
      discoverProviderModels,
      cliVersionManager: { providers: [{ providerId: 'gemini-cli', installedVersion: '0.1.0', selectedVersion: '1.0.0', availableVersions: [], preferredVersion: '1.0.0', status: 'known-incompatible', message: 'Unsupported version.', running: false, lastCommand: '', lastOutput: '' }] },
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => { root.render(<NewChatModal />); await Promise.resolve() })

    expect(discoverProviderModels).not.toHaveBeenCalled()

    act(() => root.unmount())
    host.remove()
  })

  it('does not offer a provider disabled on the selected computer, like a build-excluded provider', async () => {
    const addSession = vi.fn().mockResolvedValue(true)
    useAppStore.setState({ addSession })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => { root.render(<NewChatModal />); await Promise.resolve() })
    const tab = (label: string) => document.body.querySelector<HTMLButtonElement>(`button[aria-label="${label}"]`)
    expect(tab('Gemini')?.getAttribute('aria-pressed')).toBe('true')

    // Switching the open provider off moves New chat and its picker to the next provider in the same render.
    await act(async () => { useAppStore.setState({ providerAvailability: [{ providerId: 'gemini-cli', executionHostId: 'local', enabled: false }] }) })
    expect(tab('Gemini')).toBeNull()
    expect(tab('Codex')?.getAttribute('aria-pressed')).toBe('true')
    await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!.click())
    expect(addSession.mock.calls[0]?.[2]).toBe('codex-cli')

    // The same provider disabled only on another computer is still offered here.
    await act(async () => { useAppStore.setState({ providerAvailability: [{ providerId: 'gemini-cli', executionHostId: 'lab', enabled: false }] }) })
    expect(tab('Gemini')).not.toBeNull()
    act(() => root.unmount())
    host.remove()
  })

  it('directs provider repairs to Settings without running repair actions', async () => {
    const refreshCliProviderVersion = vi.fn().mockResolvedValue(true)
    const applyCliProviderVersion = vi.fn().mockResolvedValue(true)
    useAppStore.setState({
      refreshCliProviderVersion,
      applyCliProviderVersion,
      cliVersionManager: { providers: [{ providerId: 'gemini-cli', installedVersion: '0.1.0', selectedVersion: '1.0.0', availableVersions: [{ version: '1.0.0', preferred: true }], preferredVersion: '1.0.0', status: 'known-incompatible', message: 'Unsupported version.', running: false, lastCommand: '', lastOutput: '' }] },
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))
    expect(document.body.textContent).toContain('Unsupported version.')
    expect(document.body.textContent).toContain('Settings > CLI Version')
    expect(Array.from(document.body.querySelectorAll('button')).some((button) => /Install supported version|Check again/.test(button.textContent ?? ''))).toBe(false)
    expect(applyCliProviderVersion).not.toHaveBeenCalled()
    expect(refreshCliProviderVersion).not.toHaveBeenCalled()
    act(() => root.unmount())
    host.remove()
  })

  it('blocks terminal creation when the provider executable is unavailable', async () => {
    const addSession = vi.fn().mockResolvedValue(true)
    useAppStore.setState({
      addSession,
      cliVersionManager: { providers: [{ providerId: 'gemini-cli', installedVersion: '', selectedVersion: '', availableVersions: [], preferredVersion: '', status: 'unavailable', message: 'CLI unavailable.', running: false, lastCommand: '', lastOutput: '' }] },
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))

    const structured = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))
    const terminal = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))
    act(() => structured?.click())
    expect(addSession).not.toHaveBeenCalled()
    expect(terminal?.getAttribute('aria-disabled')).toBe('true')
    await act(async () => { terminal?.click(); await Promise.resolve() })
    expect(addSession).not.toHaveBeenCalled()

    act(() => root.unmount())
    host.remove()
  })

  it('creates a folder chat with the provider and model selected by the user', () => {
    const addSession = vi.fn()
    const setNewChatModalOpen = vi.fn()
    useAppStore.setState({ addSession, setNewChatModalOpen })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))

    act(() => document.body.querySelector<HTMLButtonElement>('button[aria-label="Codex"]')?.click())
    expect(setNewChatModalOpen).not.toHaveBeenCalled()

    const gpt = Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="menuitemradio"]')).find((option) =>
      option.textContent?.includes('GPT-5.4')
    )
    act(() => gpt?.click())

    const reasoning = document.body.querySelector<HTMLButtonElement>('button[aria-label="Reasoning effort"]')!
    act(() => reasoning.click())
    const high = Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((option) =>
      option.textContent?.startsWith('High')
    )
    act(() => high?.click())

    const create = Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.startsWith('Create chat'))
    act(() => create?.click())

	expect(addSession).toHaveBeenCalledWith('New chat', 'project', 'codex-cli', 'gpt-5.4', 'high', 'chat')

    act(() => root.unmount())
    host.remove()
  })

  it('shows one inline provider and model picker at a fixed height with no popup trigger', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))
    expect(document.body.querySelector('button[aria-label="Model"]')).toBeNull()
    expect(document.body.querySelector('button[aria-label="Codex"]')).not.toBeNull()
    expect(document.body.querySelector<HTMLElement>('[data-testid="model-options"]')?.style.maxHeight).toBe('400px')
    expect(document.body.querySelector('[role="menuitemradio"]')).not.toBeNull()
    act(() => root.unmount())
    host.remove()
  })

  it('filters the new chat model picker with the composer search', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      const search = document.body.querySelector<HTMLInputElement>('input[aria-label="Search models"]')!
      act(() => {
        Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(search, 'no-such-model-xyz')
        search.dispatchEvent(new Event('input', { bubbles: true }))
      })
      expect(document.body.querySelector('[data-testid="model-options"] [role="status"]')?.textContent).toContain('No matching models')
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('defaults to the available workspace when opened globally', () => {
    const addSession = vi.fn()
    useAppStore.setState({ addSession, newChatFolderId: null })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))

    const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))
    expect(create?.disabled).toBe(false)
    act(() => create?.click())
    expect(addSession).toHaveBeenCalledWith('New chat', 'project', 'gemini-cli', '', '', 'chat')

    act(() => root.unmount())
    host.remove()
  })

  it('searches sidebar groups and creates in the selected durable workspace', async () => {
    const addSession = vi.fn().mockResolvedValue(true)
    useAppStore.setState({ addSession, folders: [
      ...useAppStore.getState().folders,
      { id: 'backend', name: 'Project', parentId: null, directory: '/tmp/backend', isExpanded: false, createdAt: new Date() },
    ], resourceCollections: [{ id: 'services', name: 'Services', collapsed: true, references: [
      { id: 'ref', type: 'workspace-folder', target: 'backend', label: 'Backend' },
    ] }] })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      act(() => document.body.querySelector<HTMLButtonElement>('[role="combobox"][aria-label="Folder"]')!.click())
      const search = document.querySelector<HTMLInputElement>('[aria-label="Search workspaces"]')!
      act(() => {
        Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(search, 'services backend')
        search.dispatchEvent(new Event('input', { bubbles: true }))
      })
      expect(document.querySelectorAll('[role="option"]')).toHaveLength(1)
      act(() => search.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true })))
      const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
      await act(async () => { create.click(); await Promise.resolve() })
      expect(addSession).toHaveBeenCalledWith('New chat', 'backend', 'gemini-cli', '', '', 'chat')
      expect(useAppStore.getState().resourceCollections[0].collapsed).toBe(true)
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('keeps case-sensitive local workspace model catalogues isolated', () => {
    useAppStore.setState({ folders: [{ id: 'project', name: 'Project', parentId: null, directory: '/tmp/Project', isExpanded: true, createdAt: new Date() }],
      providerModelCatalogs: ['/tmp/project', '/tmp/Project'].map((workspaceDirectory, index) => ({
        providerId: 'gemini-cli', executionHostId: 'local', workspaceDirectory, currentModelId: '', modelsLoading: false, modelRefreshError: '',
        availableModels: [{ id: `scoped-${index}`, name: index ? 'Correct workspace' : 'Different workspace', description: '' }],
      })),
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      expect(document.body.textContent).toContain('Correct workspace')
      expect(document.body.textContent).not.toContain('Different workspace')
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('uses explicit ephemeral discovery on the selected remote host even when a matching chat exists', async () => {
    const addSession = vi.fn().mockResolvedValue(true)
    const discoverProviderModels = vi.fn().mockResolvedValue(true)
    useAppStore.setState({
      addSession,
      discoverProviderModels,
	  providers: [{ id: 'opencode-cli', name: 'OpenCode CLI', shortName: 'OpenCode', color: '#22c55e', description: '' }],
	  defaultNewChatProviderId: 'opencode-cli',
	  providerChatDefaults: { 'opencode-cli': { modelId: 'controller-default', approvalMode: 'default', commandSafetyTier: 'off', memoryEnabled: true, reasoningEffort: 'high', serviceTier: '' } },
      hostScopedSettingsValues: { lab: { defaultNewChatProviderId: 'opencode-cli', providerChatDefaults: { 'opencode-cli': { modelId: '', approvalMode: 'default', commandSafetyTier: 'off', memoryEnabled: true, reasoningEffort: '', serviceTier: '' } }, mcpServers: [] } },
	  sessions: [{
		id: 'existing-remote-chat',
		name: 'Existing remote chat',
		viewMode: 'chat',
		folderId: null,
		providerId: 'opencode-cli',
		executionHostId: 'lab',
		workspaceDirectory: '/srv/project',
		createdAt: new Date(),
		updatedAt: new Date(),
	  }],
	  folders: [],
	  newChatFolderId: null,
      executionHosts: [
        { id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
        { id: 'lab', label: 'Home lab', transport: 'ssh', sshAlias: 'home-lab', runnerStatus: 'ready', runnerVersion: '0.1.0', platform: 'linux', architecture: 'arm64', lastSeenAt: '' },
      ],
	  providerModelCatalogs: [
		{
		  providerId: 'opencode-cli',
		  workspaceDirectory: '/srv/Project',
		  executionHostId: 'lab',
		  availableModels: [{ id: 'wrong-case', name: 'Wrong Case', description: 'Different Linux workspace' }],
		  currentModelId: '',
		  modelsLoading: false,
		  modelRefreshError: '',
		},
		{
		  providerId: 'opencode-cli',
		  workspaceDirectory: '/srv/project',
		  executionHostId: 'local',
		  availableModels: [{ id: 'local-only', name: 'Local Only', description: 'Controller model' }],
		  currentModelId: '',
		  modelsLoading: false,
		  modelRefreshError: '',
		},
		{
		  providerId: 'opencode-cli',
		  workspaceDirectory: '/srv/project',
		  executionHostId: 'lab',
		  availableModels: [],
		  configOptions: [{ id: 'model', name: 'Model', description: '', category: 'model', currentValue: '', options: [{ value: 'remote-only', name: 'Remote Only', description: 'Target model' }] }],
		  currentModelId: '',
		  modelsLoading: false,
		  modelRefreshError: '',
		},
	  ],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => { root.render(<NewChatModal />); await Promise.resolve() })

      const remoteHost = document.body.querySelector<HTMLButtonElement>('button[aria-label="Home lab"]')
      act(() => remoteHost?.click())
      discoverProviderModels.mockClear()
      const remoteWorkspace = document.body.querySelector<HTMLInputElement>('input[placeholder="/absolute/path/on/selected/host"]')!
      act(() => {
        Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(remoteWorkspace, '/srv/project')
        remoteWorkspace.dispatchEvent(new Event('input', { bubbles: true }))
      })
      expect(discoverProviderModels).not.toHaveBeenCalled()
      await act(async () => {
        Array.from(document.body.querySelectorAll<HTMLButtonElement>('button'))
        .find((button) => button.getAttribute('aria-label') === 'Discover remote models')?.click()
        await Promise.resolve()
      })
      const modelMenu = document.body.querySelector('[data-testid="model-options"]')
      expect(modelMenu?.textContent).toContain('Remote Only')
      expect(modelMenu?.textContent).not.toContain('Local Only')
      expect(modelMenu?.textContent).not.toContain('Wrong Case')
      expect(modelMenu?.textContent).not.toContain('Controller Default')
      act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="menuitemradio"]'))
        .find((option) => option.textContent?.includes('Remote Only'))?.click())
      const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button'))
        .find((button) => button.textContent?.startsWith('Create chat'))
      await act(async () => { create?.click(); await Promise.resolve() })

      expect(discoverProviderModels).toHaveBeenCalledWith('', 'opencode-cli', '/srv/project', 'lab')
      expect(document.body.textContent).toContain('Computer Use is off for remote chats.')
      expect(document.body.textContent).not.toContain('A workspace is required')
      expect(addSession).toHaveBeenCalledWith('New chat', null, 'opencode-cli', 'remote-only', '', 'chat', 'lab', '/srv/project')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

	it('accepts Windows drive and UNC workspace paths for a ready remote host', async () => {
	  const addSession = vi.fn().mockResolvedValue(true)
	  useAppStore.setState({
		addSession,
		folders: [],
		newChatFolderId: null,
		executionHosts: [
		  { id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
		  { id: 'windows', label: 'Windows PC', transport: 'ssh', sshAlias: 'windows-pc', runnerStatus: 'ready', runnerVersion: '4.5.7', platform: 'windows', architecture: 'x86_64', lastSeenAt: '' },
		],
	  })
	  const host = document.createElement('div')
	  document.body.appendChild(host)
	  const root = createRoot(host)
	  await act(async () => { root.render(<NewChatModal />); await Promise.resolve() })

	  act(() => document.body.querySelector<HTMLButtonElement>('button[aria-label="Windows PC"]')?.click())
	  const input = document.body.querySelector<HTMLInputElement>('input[placeholder="/absolute/path/on/selected/host"]')!
	  const create = () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button'))
		.find((button) => button.textContent?.startsWith('Create chat'))!
	  for (const path of ['C:\\work\\project', '\\\\server\\share']) {
		act(() => {
		  Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(input, path)
		  input.dispatchEvent(new Event('input', { bubbles: true }))
		})
		expect(create().disabled).toBe(false)
	  }

	  act(() => root.unmount())
	  host.remove()
	})

  it('browses a remote workspace only after the user requests it', async () => {
    const listRemoteDirectories = vi.fn(async (_hostId: string, directory: string) => ({
      ok: true as const,
      listing: {
        directory,
        parentDirectory: directory === '/' ? '' : '/',
        directories: directory === '/' ? [{ name: 'srv', path: '/srv' }] : [],
        truncated: false,
      },
    }))
    useAppStore.setState({
      folders: [],
      newChatFolderId: null,
      providers: [{ id: 'opencode-cli', name: 'OpenCode CLI', shortName: 'OpenCode', color: '#fff', description: '' }],
      defaultNewChatProviderId: 'opencode-cli',
      listRemoteDirectories,
      executionHosts: [
        { id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: 'macos', architecture: 'arm64', lastSeenAt: '' },
        { id: 'lab', label: 'Homelab', transport: 'ssh', sshAlias: 'uam-homelab', runnerStatus: 'ready', runnerVersion: '4.8.0-alpha', platform: 'linux', architecture: 'x86_64', lastSeenAt: '' },
      ],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => { root.render(<NewChatModal />); await Promise.resolve() })

    act(() => document.body.querySelector<HTMLButtonElement>('button[aria-label="Homelab"]')?.click())
    expect(listRemoteDirectories).not.toHaveBeenCalled()

    await act(async () => {
      Array.from(document.body.querySelectorAll<HTMLButtonElement>('button'))
        .find((button) => button.textContent === 'Browse')?.click()
      await Promise.resolve()
    })
    expect(listRemoteDirectories).toHaveBeenCalledWith('lab', '/')
    await act(async () => {
      Array.from(document.body.querySelectorAll<HTMLButtonElement>('button'))
        .find((button) => button.textContent === 'srv')?.click()
      await Promise.resolve()
    })
    act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button'))
      .find((button) => button.textContent === 'Use this directory')?.click())

    expect(document.body.querySelector<HTMLInputElement>('input[placeholder="/absolute/path/on/selected/host"]')?.value).toBe('/srv')
    act(() => root.unmount())
    host.remove()
  })

  it.each(['default', 'explicit'] as const)('keeps new-chat %s reasoning independent of another live chat model', async (selection) => {
    const previous = useAppStore.getState()
    const addSession = vi.fn().mockResolvedValue(false)
    const discoverProviderModels = vi.fn().mockResolvedValue(true)
    const models = [
      { id: 'model-a', name: 'Catalog default A', description: 'Provider catalog default.', supportedReasoningEfforts: ['low'], defaultReasoningEffort: 'low' },
      { id: 'model-b', name: 'Live chat B', description: 'Another chat selected this model.', supportedReasoningEfforts: ['high'], defaultReasoningEffort: 'high' },
    ]
    useAppStore.setState({
      addSession,
      discoverProviderModels,
      defaultNewChatProviderId: 'codex-cli',
      providerChatDefaults: { 'codex-cli': { modelId: '', reasoningEffort: '', approvalMode: 'default', commandSafetyTier: 'off', memoryEnabled: true, serviceTier: '' } },
      sessions: [{ id: 'other-chat', name: 'Other chat', providerId: 'codex-cli', folderId: 'project', workspaceDirectory: '/tmp/project', viewMode: 'chat', createdAt: new Date(), updatedAt: new Date() }],
      acpBindingBySessionId: { 'other-chat': {
        sessionId: 'other-native', threadId: '', providerId: 'codex-cli', protocolKind: 'codex-app-server',
        running: true, lifecycleState: 'ready', processing: true, processingStartedAtMs: null,
        readySinceLastSelect: false, lastError: '', recentStderr: '', lastExitCode: null,
        diagnostics: [], toolCalls: [], planEntries: [], availableModes: [], currentModeId: 'default',
        availableModels: models, currentModelId: 'model-b', turnEvents: [], turnUserMessageIndex: -1,
        turnAssistantMessageIndex: -1, turnSerial: 1, pendingPermission: null, pendingUserInput: null,
        agentInfo: null, modelsLoading: false, modelRefreshError: '',
      } },
      providerModelCatalogs: [{ providerId: 'codex-cli', workspaceDirectory: '/tmp/project', executionHostId: 'local', availableModels: models, currentModelId: 'model-a', modelsLoading: false, modelRefreshError: '' }],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => { root.render(<NewChatModal />) })
      const selectedLabel = selection === 'default' ? 'Default' : 'Live chat B'
      const model = Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="menuitemradio"]'))
        .find((option) => option.querySelector('.uam-np-model__name > span')?.textContent === selectedLabel)
      expect(model).toBeDefined()
      act(() => model!.click())
      expect(document.body.querySelector('[role="menuitemradio"][aria-checked="true"]')?.textContent).toContain(selectedLabel)
      expect(addSession).not.toHaveBeenCalled()
      expect(discoverProviderModels).not.toHaveBeenCalled()

      const expectedEffort = selection === 'default' ? 'low' : 'high'
      const expectedLabel = selection === 'default' ? 'Low' : 'High'
      const reasoning = document.body.querySelector<HTMLButtonElement>('button[aria-label="Reasoning effort"]')!
      expect(reasoning).not.toBeNull()
      expect.soft(reasoning.textContent).toContain(expectedLabel)
      act(() => reasoning.click())
      const list = document.querySelector('[role="listbox"][aria-label="Reasoning effort"]')!
      expect(list).not.toBeNull()
      expect.soft(Array.from(list.querySelectorAll('[role="option"]')).map((option) => option.querySelector('span.block')?.textContent)).toEqual([expectedLabel])
      act(() => list.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))

      const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
      await act(async () => { create.click() })
      expect(addSession).toHaveBeenCalledTimes(1)
      expect.soft(addSession).toHaveBeenCalledWith('New chat', 'project', 'codex-cli', selection === 'default' ? '' : 'model-b', expectedEffort, 'chat')
      expect(useAppStore.getState().acpBindingBySessionId['other-chat'].currentModelId).toBe('model-b')
      expect(discoverProviderModels).not.toHaveBeenCalled()
    } finally {
      act(() => root.unmount())
      host.remove()
      useAppStore.setState(previous, true)
    }
  })

  it('creates with the provider-default model and runtime-default effort shown when saved defaults are empty', () => {
    const addSession = vi.fn()
    useAppStore.setState({
      addSession,
      sessions: [{
        id: 'codex-existing',
        name: 'Codex',
        viewMode: 'chat',
        folderId: 'project',
        providerId: 'codex-cli',
		workspaceDirectory: '/tmp/project',
        createdAt: new Date(),
        updatedAt: new Date(),
      }],
      acpBindingBySessionId: {
        'codex-existing': {
          sessionId: 'native-codex',
          providerId: 'codex-cli',
          protocolKind: 'codex-app-server',
          threadId: '',
          running: false,
          lifecycleState: 'stopped',
          processing: false,
          processingStartedAtMs: null,
          readySinceLastSelect: false,
          lastError: '',
          recentStderr: '',
          lastExitCode: null,
          diagnostics: [],
          toolCalls: [],
          planEntries: [],
          availableModes: [],
          currentModeId: 'default',
          availableModels: [{
            id: 'gpt-5.6-sol',
            name: 'GPT-5.6-Sol',
            description: 'Latest frontier model.',
            defaultReasoningEffort: 'low',
            supportedReasoningEfforts: ['low', 'medium', 'high', 'xhigh'],
          }],
          currentModelId: '',
          turnEvents: [],
          turnUserMessageIndex: -1,
          turnAssistantMessageIndex: -1,
          turnSerial: 0,
          pendingPermission: null,
          pendingUserInput: null,
          agentInfo: null,
        },
      },
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))

    const codex = document.body.querySelector<HTMLButtonElement>('button[aria-label="Codex"]')
    act(() => codex?.click())
    act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="menuitemradio"]')).find((option) => option.textContent?.includes('Default'))?.click())

    expect(document.body.querySelector('[role="menuitemradio"][aria-checked="true"]')?.textContent).toContain('Default')
    const reasoning = document.body.querySelector<HTMLButtonElement>('button[aria-label="Reasoning effort"]')!
    expect(reasoning.textContent).toContain('Low')
    const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button'))
      .find((button) => button.textContent?.startsWith('Create chat'))
    act(() => create?.click())

    expect(addSession).toHaveBeenCalledWith('New chat', 'project', 'codex-cli', '', 'low', 'chat')

    act(() => root.unmount())
    host.remove()
  })

  it('submits once while creation is pending and unlocks after failure', async () => {
    let finishCreation: (created: boolean) => void = () => {}
    const addSession = vi.fn()
      .mockImplementationOnce(() => new Promise<boolean>((resolve) => { finishCreation = resolve }))
      .mockResolvedValueOnce(true)
    useAppStore.setState({ addSession })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))

    const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button'))
      .find((button) => button.textContent?.startsWith('Create chat'))!
    act(() => {
      create.click()
      create.click()
    })

    expect(addSession).toHaveBeenCalledTimes(1)
    expect(create.disabled).toBe(true)
    expect(create.getAttribute('aria-busy')).toBe('true')

    await act(async () => {
      finishCreation(false)
      await Promise.resolve()
    })
    expect(create.disabled).toBe(false)
    expect(document.body.querySelector('[role="alert"]')?.textContent).toContain('chat could not be created')

    await act(async () => {
      create.click()
      await Promise.resolve()
    })
    expect(addSession).toHaveBeenCalledTimes(2)

    act(() => root.unmount())
    host.remove()
  })

  it('cannot be dismissed while chat creation is committing', async () => {
    let finishCreation: (created: boolean) => void = () => {}
    const addSession = vi.fn(() => new Promise<boolean>((resolve) => { finishCreation = resolve }))
    const setNewChatModalOpen = vi.fn()
    useAppStore.setState({ addSession, setNewChatModalOpen })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))

    const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button'))
      .find((button) => button.textContent?.startsWith('Create chat'))!
    act(() => create.click())
    act(() => {
      window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
      ;(document.body.querySelector('button[aria-label="Close new chat"]') as HTMLButtonElement).click()
      expect(Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Cancel')?.disabled).toBe(true)
      document.body.querySelector('.uam-overlay')!.dispatchEvent(new MouseEvent('mousedown', { bubbles: true }))
    })

    expect(setNewChatModalOpen).not.toHaveBeenCalled()

    await act(async () => {
      finishCreation(false)
      await Promise.resolve()
    })
    act(() => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))
    expect(setNewChatModalOpen).toHaveBeenCalledWith(false)

    act(() => root.unmount())
    host.remove()
  })

  it('dismisses model discovery errors without hiding a new failure or losing retry', async () => {
    let discoveryCalls = 0
    window.cefQuery = ({ request, onSuccess }) => {
      if (JSON.parse(request).action !== 'discoverProviderModels') {
        onSuccess('{}')
        return
      }
      discoveryCalls += 1
      expect(JSON.parse(request).payload.chatId).toBe('')
      onSuccess(JSON.stringify({ started: true, pending: true }))
    }
    useAppStore.setState({
      sessions: [{
        id: 'gemini-existing',
        name: 'Gemini',
        viewMode: 'chat',
        folderId: 'project',
        providerId: 'gemini-cli',
		workspaceDirectory: '/tmp/project',
        createdAt: new Date(),
        updatedAt: new Date(),
      }],
      acpBindingBySessionId: {
        'gemini-existing': {
          sessionId: 'native-gemini',
          threadId: '',
          providerId: 'gemini-cli',
          protocolKind: 'gemini-acp',
          running: false,
          lifecycleState: 'stopped',
          processing: false,
          processingStartedAtMs: null,
          readySinceLastSelect: false,
          lastError: '',
          recentStderr: '',
          lastExitCode: null,
          diagnostics: [],
          toolCalls: [],
          planEntries: [],
          availableModes: [],
          currentModeId: 'default',
          availableModels: [],
          currentModelId: '',
          turnEvents: [],
          turnUserMessageIndex: -1,
          turnAssistantMessageIndex: -1,
          turnSerial: 0,
          pendingPermission: null,
          pendingUserInput: null,
          agentInfo: null,
          modelsLoading: false,
          modelRefreshError: 'Model discovery failed.',
        },
      },
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => {
      root.render(<NewChatModal />)
      await Promise.resolve()
    })

    expect(document.body.querySelector('[role="alert"]')?.textContent).toContain('Model discovery failed.')
    act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Dismiss model refresh error"]')!.click())
    expect(document.body.querySelector('[role="alert"]')).toBeNull()
    expect(useAppStore.getState().acpBindingBySessionId['gemini-existing'].modelRefreshError).toBe('Model discovery failed.')
    act(() => useAppStore.setState((state) => ({
      acpBindingBySessionId: {
        ...state.acpBindingBySessionId,
        'gemini-existing': { ...state.acpBindingBySessionId['gemini-existing'], modelRefreshError: 'Provider disconnected.' },
      },
    })))
    expect(document.body.querySelector('[role="alert"]')?.textContent).toContain('Provider disconnected.')
    const retry = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Retry')
    await act(async () => {
      retry?.click()
      await Promise.resolve()
    })
    expect(discoveryCalls).toBe(1)

    act(() => root.unmount())
    host.remove()
    delete window.cefQuery
  })

	it('displays workspace-scoped models before the first chat and refreshes only explicitly', async () => {
	  const requests: Array<{ action: string; payload?: Record<string, unknown> }> = []
	  window.cefQuery = ({ request, onSuccess }) => {
		requests.push(JSON.parse(request))
		onSuccess(JSON.stringify({ started: true, pending: true }))
	  }
	  useAppStore.setState({
		defaultNewChatProviderId: 'codex-cli',
		sessions: [],
		providerModelCatalogs: [{
		  providerId: 'codex-cli',
		  workspaceDirectory: '/tmp/project',
		  executionHostId: 'local',
		  availableModels: [{ id: 'gpt-first-chat', name: 'GPT First Chat', description: 'Discovered without a chat.' }],
		  currentModelId: 'gpt-first-chat',
		  modelsLoading: false,
		  modelRefreshError: '',
		}],
	  })
	  const host = document.createElement('div')
	  document.body.appendChild(host)
	  const root = createRoot(host)
	  await act(async () => { root.render(<NewChatModal />); await Promise.resolve() })

	  expect(document.body.querySelector('[role="menuitemradio"][aria-checked="true"]')?.textContent).toContain('Default')
	  expect(document.body.querySelector('[data-testid="model-options"]')?.textContent).toContain('GPT First Chat')
	  expect(requests).toEqual([])
	  await act(async () => {
	    Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.getAttribute('aria-label') === 'Refresh models')?.click()
	  })
	  expect(requests).toContainEqual(expect.objectContaining({
		action: 'discoverProviderModels',
		payload: { chatId: '', providerId: 'codex-cli', workspaceDirectory: '/tmp/project', executionHostId: 'local' },
	  }))

	  act(() => root.unmount())
	  host.remove()
	  delete window.cefQuery
	})

  it('blocks chat creation and offers to create a workspace when none exists', async () => {
    const browseFolderDirectory = vi.fn().mockResolvedValue('/tmp/New Workspace')
    const addFolder = vi.fn().mockResolvedValue(false)
    useAppStore.setState({ folders: [], newChatFolderId: null, browseFolderDirectory, addFolder })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))
    expect(document.body.textContent).not.toContain('Choose a workspace.')
    expect(document.body.querySelector('[role="alert"]')).toBeNull()
    expect(Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))?.getAttribute('aria-disabled')).toBe('true')
    const createWorkspace = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Choose workspace')
    await act(async () => { createWorkspace?.click(); await Promise.resolve(); await Promise.resolve() })
    expect(addFolder).toHaveBeenCalledWith('New Workspace', null, '/tmp/New Workspace')
    expect(document.body.querySelectorAll('[role="alert"]')).toHaveLength(1)
    expect(document.body.querySelector('[role="alert"]')?.textContent).toBe('The workspace could not be created. Choose another folder.')
    act(() => root.unmount())
    host.remove()
  })

  it('uses consistent field labels and a neutral close control', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))
    const label = (text: string) => Array.from(document.body.querySelectorAll<HTMLElement>('div')).find((element) => element.textContent?.trim() === text)
    expect(label('Runs on')?.style.color).toBe('var(--text-2)')
    expect(label('Folder')?.tagName).toBe('DIV')
    expect(document.body.querySelector<HTMLButtonElement>('[aria-label="Close new chat"]')?.className).toContain('uam-iconbtn--ghost')
    act(() => root.unmount())
    host.remove()
  })

  it('remembers host workspaces and provider choices with explicit remote default overrides', async () => {
    const addSession = vi.fn().mockResolvedValue(false)
    const defaults = { modelId: 'reasoning-model', approvalMode: 'default' as const, commandSafetyTier: 'off' as const, memoryEnabled: true, reasoningEffort: 'high', serviceTier: '' }
    useAppStore.setState({
      addSession,
      defaultNewChatProviderId: 'codex-cli',
      providerChatDefaults: { 'codex-cli': defaults },
      hostScopedSettingsValues: {
        lab: { defaultNewChatProviderId: 'codex-cli', providerChatDefaults: { 'codex-cli': { ...defaults, modelId: '', reasoningEffort: '' } }, mcpServers: [] },
        pc: { defaultNewChatProviderId: 'codex-cli', providerChatDefaults: { 'codex-cli': { ...defaults, modelId: '', reasoningEffort: '' } }, mcpServers: [] },
      },
      executionHosts: [...useAppStore.getState().executionHosts,
        { id: 'lab', label: 'Home lab', transport: 'ssh', sshAlias: 'lab', runnerStatus: 'ready', runnerVersion: '1', platform: 'linux', architecture: 'x64', lastSeenAt: '' },
        { id: 'pc', label: 'Desktop PC', transport: 'ssh', sshAlias: 'pc', runnerStatus: 'ready', runnerVersion: '1', platform: 'windows', architecture: 'x64', lastSeenAt: '' }],
      folders: [...useAppStore.getState().folders, { id: 'remote', name: 'Remote', parentId: null, directory: '/srv/remote', executionHostId: 'lab', isExpanded: true, createdAt: new Date() }],
      providerModelCatalogs: [{ providerId: 'codex-cli', workspaceDirectory: '/tmp/project', executionHostId: 'local', currentModelId: 'reasoning-model', modelsLoading: false, modelRefreshError: '', availableModels: [
        { id: 'reasoning-model', name: 'Reasoning model', description: '', supportedReasoningEfforts: ['low', 'high'], defaultReasoningEffort: 'low' },
        { id: 'plain-model', name: 'Plain model', description: '', supportedReasoningEfforts: [] },
      ] }],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => { root.render(<NewChatModal />) })
      const click = (label: string) => act(() => {
        const button = Array.from(document.querySelectorAll<HTMLButtonElement>('button')).find((item) => item.getAttribute('aria-label') === label || (item.getAttribute('role') === 'option' && item.querySelector('span.block')?.textContent === label) || (item.getAttribute('role') === 'menuitemradio' && item.querySelector('.uam-np-model__name > span')?.textContent === label))!
        button.click()
      })
      const setInput = (label: string, value: string) => act(() => {
        const input = labelledInput(label)!
        Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, value)
        input.dispatchEvent(new Event('input', { bubbles: true }))
      })
      expect(document.body.querySelector('[aria-label="Codex"]')?.getAttribute('aria-pressed')).toBe('true')
      expect(document.body.querySelector('[aria-label="This computer"]')?.getAttribute('aria-pressed')).toBe('true')
      setInput('Chat name', 'Keep my draft')
      click('Home lab')
      expect(document.body.querySelector('[role="menuitemradio"][aria-checked="true"]')?.textContent).toContain('Default')
      click('Folder')
      click('New remote workspace…')
      setInput('Remote workspace path', '/srv/custom')
      click('Desktop PC')
      click('Home lab')
      expect(labelledInput('Remote workspace path')?.value).toBe('/srv/custom')
      expect(labelledInput('Remote workspace path')?.readOnly).toBe(false)
      act(() => useAppStore.setState({ folders: [...useAppStore.getState().folders] }))
      expect(document.body.querySelector('[aria-label="Home lab"]')?.getAttribute('aria-pressed')).toBe('true')
      click('This computer')
      expect(document.body.querySelector('[role="menuitemradio"][aria-checked="true"]')?.textContent).toContain('Reasoning model')
      expect(document.body.querySelector('[aria-label="Reasoning effort"]')?.textContent).toContain('High')
      click('Plain model')
      expect(document.body.querySelector('[aria-label="Reasoning effort"]')).toBeNull()
      click('Gemini')
      click('Codex')
      expect(document.body.querySelector('[role="menuitemradio"][aria-checked="true"]')?.textContent).toContain('Plain model')
      await act(async () => { Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!.click() })
      expect(addSession).toHaveBeenCalledWith('Keep my draft', 'project', 'codex-cli', 'plain-model', '', 'chat')
      expect(labelledInput('Chat name')?.value).toBe('Keep my draft')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('keeps all five providers selectable and honors the saved provider default', () => {
    const providers = [
      ['gemini-cli', 'Gemini'], ['codex-cli', 'Codex'], ['opencode-cli', 'OpenCode'], ['claude-cli', 'Claude'], ['copilot-cli', 'Copilot'],
    ].map(([id, shortName]) => ({ id, name: shortName, shortName, color: '#fff', description: '' }))
    useAppStore.setState({ providers, defaultNewChatProviderId: 'claude-cli' })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))
    for (const provider of providers) expect(document.body.querySelector<HTMLButtonElement>(`button[aria-label="${provider.shortName}"]`)?.disabled).toBe(false)
    expect(document.body.querySelector('[aria-label="Claude"]')?.getAttribute('aria-pressed')).toBe('true')
    act(() => root.unmount())
    host.remove()
  })

  it('retains the draft and allows retry after a rejected create action', async () => {
    const addSession = vi.fn().mockRejectedValueOnce(new Error('Connection lost while creating chat.')).mockResolvedValueOnce(false)
    const setNewChatModalOpen = vi.fn()
    useAppStore.setState({ addSession, setNewChatModalOpen })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))
    const name = labelledInput('Chat name')!
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(name, 'Unsent draft')
      name.dispatchEvent(new Event('input', { bubbles: true }))
    })
    const create = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
    await act(async () => { create.click() })
    expect(document.body.textContent).toContain('Connection lost while creating chat.')
    expect(name.value).toBe('Unsent draft')
    expect(create.disabled).toBe(false)
    expect(setNewChatModalOpen).not.toHaveBeenCalled()
    await act(async () => { create.click() })
    expect(addSession).toHaveBeenCalledTimes(2)
    act(() => root.unmount())
    host.remove()
  })

  it('rejects invalid remote paths on Enter and blocks incompatible Copilot fallback', async () => {
    const addSession = vi.fn().mockResolvedValue(false)
    useAppStore.setState({ addSession,
      providers: [{ id: 'copilot-cli', name: 'Copilot', shortName: 'Copilot', color: '#fff', description: '' }],
      defaultNewChatProviderId: 'copilot-cli',
      cliVersionManager: { providers: [{ providerId: 'copilot-cli', installedVersion: 'old', selectedVersion: '', availableVersions: [], preferredVersion: '', status: 'known-incompatible', message: 'Incompatible Copilot version.', running: false, lastCommand: '', lastOutput: '' }] },
      executionHosts: [...useAppStore.getState().executionHosts, { id: 'lab', label: 'Home lab', transport: 'ssh', sshAlias: 'lab', runnerStatus: 'ready', runnerVersion: '1', platform: 'linux', architecture: 'x64', lastSeenAt: '' }],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<NewChatModal />))
    const create = () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
    expect(create().getAttribute('aria-disabled')).toBe('true')
    expect(document.body.textContent).toContain('Terminal fallback is also unavailable.')
    expect(document.body.querySelector('[role="alert"]')?.textContent).toContain('Terminal fallback is also unavailable.')
    expect((document.body.querySelector('[role="alert"]') as HTMLElement).style.color).toBe('var(--error)')
    act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Home lab"]')!.click())
    const path = labelledInput('Remote workspace path')!
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(path, 'relative')
      path.dispatchEvent(new Event('input', { bubbles: true }))
    })
    expect(create().getAttribute('aria-disabled')).toBe('true')
    await act(async () => labelledInput('Chat name')!.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true })))
    expect(addSession).not.toHaveBeenCalled()
    act(() => root.unmount())
    host.remove()
  })
  it('offers automatic routing only for a configured source and preserves explicit creation by default', async () => {
    const addSession = vi.fn().mockResolvedValue(true)
    useAppStore.setState({ addSession, providerChatDefaults: { 'gemini-cli': { modelId: 'local-account-model', reasoningEffort: 'high', approvalMode: 'default', commandSafetyTier: 'off', memoryEnabled: true, serviceTier: '' } }, providerModelCatalogs: [{ providerId: 'gemini-cli', executionHostId: 'local', workspaceDirectory: '/tmp/project', currentModelId: 'local-account-model', modelsLoading: false, modelRefreshError: '', availableModels: [{ id: 'local-account-model', name: 'Local account model', description: '' }] }] })
    const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      const automatic = () => document.body.querySelector<HTMLButtonElement>('button[aria-label="Automatic"]')!
      // Unavailable but still focusable, so keyboard and screen reader users hear why (its accessible description).
      expect(automatic().getAttribute('aria-disabled')).toBe('true')
      expect(document.getElementById(automatic().getAttribute('aria-describedby')!)?.textContent).toBe('Configure routing for this workspace.')
      act(() => automatic().click())
      expect(automatic().getAttribute('aria-pressed')).toBe('false')
      const create = () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
      await act(async () => create().click())
      expect(addSession.mock.calls[0]).toHaveLength(6)
      act(() => root.render(<NewChatModal key="new-automatic-chat" />))
      act(() => useAppStore.setState({ executionRouting: { enabled: true, hosts: [{ hostId: 'ssh-a', enabled: true, maxActiveTurns: 2, providers: [{ providerId: 'gemini-cli', connectionIdentity: 'host-v1', providerConfigurationIdentity: 'provider-v1' }], workspaceMappings: [{ sourceFolderId: 'project', sourceDirectory: '/tmp/project', destinationFolderId: 'remote-project' }] }] } }))
      expect(automatic().disabled).toBe(false)
      expect(automatic().hasAttribute('aria-disabled')).toBe(false)
      act(() => automatic().click())
      expect(document.body.querySelector<HTMLButtonElement>('[role="menuitemradio"]')?.disabled).toBe(true)
      act(() => document.body.querySelector<HTMLButtonElement>('button[aria-label="This computer"]')!.click())
      expect(document.body.querySelector<HTMLButtonElement>('[role="menuitemradio"]')?.disabled).toBe(false)
      expect(document.body.querySelector('[role="menuitemradio"][aria-checked="true"]')?.textContent).toContain('Local account model')
      act(() => automatic().click())
      await act(async () => create().click())
      expect(addSession).toHaveBeenLastCalledWith('New chat', 'project', 'gemini-cli', undefined, undefined, 'chat', 'local', '/tmp/project', 'automatic')
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('passes the captured worktree context and refuses stale context instead of default isolation', async () => {
    const source = { id: 'source-chat', name: 'Source', viewMode: 'chat' as const, folderId: 'project', createdAt: new Date(), updatedAt: new Date(), executionHostId: 'local', workspaceIsolationKind: 'gitWorktree', workspaceWorktreeDirectory: '/tmp/selected-worktree', workspaceBranchName: 'selected-branch' }
    const context = { sourceChatId: source.id, expectedWorkspaceDirectory: source.workspaceWorktreeDirectory, expectedExecutionHostId: 'local' }
    const addSession = vi.fn().mockResolvedValue(false)
    const query = vi.fn()
    window.cefQuery = query
    useAppStore.setState({ sessions: [source], activeSessionId: 'unrelated-chat', newChatFolderId: 'project', newChatWorktreeContext: context, addSession, setNewChatModalOpen: originalSetNewChatModalOpen, gitEnabled: true, gitAutoWorktree: true })
    const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host)
    try {
      act(() => root.render(<NewChatModal />))
      expect(document.body.textContent).toContain('Using the selected worktree: selected-branch')
      expect(document.body.querySelector('[aria-label="Starting branch"]')).toBeNull()
      expect(query).not.toHaveBeenCalled()
      const create = () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Create chat'))!
      await act(async () => create().click())
      expect(addSession).toHaveBeenCalledOnce()
      expect(addSession.mock.calls[0].slice(6)).toEqual(['local', '', 'explicit', context])
      act(() => useAppStore.setState({ sessions: [{ ...source, workspaceWorktreeDirectory: '/tmp/replaced-worktree' }] }))
      expect(useAppStore.getState().newChatWorktreeContext).toBeNull()
      expect(document.body.textContent).toContain('The selected worktree changed')
      expect(create().disabled).toBe(true)
      await act(async () => create().click())
      expect(addSession).toHaveBeenCalledOnce()
      act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Close new chat"]')!.click())
      expect(useAppStore.getState().newChatWorktreeContext).toBeNull()
      act(() => useAppStore.getState().setNewChatModalOpen(true, 'project'))
      expect(useAppStore.getState().newChatWorktreeContext).toBeNull()
    } finally { act(() => root.unmount()); host.remove(); useAppStore.setState({ newChatWorktreeContext: null }); delete window.cefQuery }
  })

  it('projects a configured SSH host provider and model defaults when opening', async () => {
    const optionsSpy = vi.spyOn(modelOptions, 'buildModelOptions')
    useAppStore.setState({
      folders: [{ id: 'remote-fixture', name: 'Remote', parentId: null, directory: '/private-fixture', executionHostId: 'lab', isExpanded: true, createdAt: new Date() }],
      newChatFolderId: 'remote-fixture',
      executionHosts: [{ id: 'lab', label: 'Lab', transport: 'ssh', sshAlias: 'private-fixture', runnerStatus: 'ready', runnerVersion: 'test', platform: 'linux', architecture: 'x64', lastSeenAt: '' }],
      hostScopedSettingsValues: { lab: { defaultNewChatProviderId: 'codex-cli', providerChatDefaults: { 'codex-cli': { modelId: 'host-model', approvalMode: 'default', commandSafetyTier: 'off', memoryEnabled: true, memoryLevel: 'strict', reasoningEffort: 'high', serviceTier: '', smallModelMode: false } }, mcpServers: [] } },
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<NewChatModal />))
      expect(optionsSpy.mock.calls.some(call => call[1] === 'host-model' && call[3] === 'codex-cli')).toBe(true)
    } finally {
      act(() => root.unmount())
      host.remove()
      optionsSpy.mockRestore()
    }
  })


  it('is a labelled modal dialog whose fields all have labels, and returns focus to its opener on close', async () => {
    function Harness() { return useAppStore((state) => state.isNewChatModalOpen) ? <NewChatModal /> : null }
    const opener = document.createElement('button')
    opener.textContent = 'New chat'
    const host = document.createElement('div')
    document.body.append(opener, host)
    const root = createRoot(host)
    opener.focus()
    try {
      useAppStore.setState({ isNewChatModalOpen: true, setNewChatModalOpen: originalSetNewChatModalOpen })
      await act(async () => root.render(<Harness />))
      const dialog = document.body.querySelector<HTMLElement>('[role="dialog"][aria-modal="true"]')!
      expect(document.getElementById(dialog.getAttribute('aria-labelledby')!)?.textContent?.trim()).toBe('New chat')
      expect(document.activeElement).toBe(labelledInput('Chat name'))
      // Every text field and select-like control is named by a visible label or its own aria-label.
      for (const control of dialog.querySelectorAll<HTMLElement>('input, textarea, [role="combobox"]')) {
        const named = Boolean(control.getAttribute('aria-label')?.trim()) || (control as HTMLInputElement).labels?.length > 0
        expect(named, control.outerHTML.slice(0, 80)).toBe(true)
      }
      await act(async () => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))
      expect(useAppStore.getState().isNewChatModalOpen).toBe(false)
      expect(document.body.querySelector('[role="dialog"]')).toBeNull()
      expect(document.activeElement).toBe(opener)
    } finally { act(() => root.unmount()); host.remove(); opener.remove() }
  })

  it('returns from the remote directory browser step to its Browse button', async () => {
    const listRemoteDirectories = vi.fn(async (_id: string, directory: string) => ({ ok: true as const, listing: { directory, parentDirectory: '/', directories: [], truncated: false } }))
    useAppStore.setState({ listRemoteDirectories,
      executionHosts: [...useAppStore.getState().executionHosts, { id: 'lab', label: 'Home lab', transport: 'ssh', sshAlias: 'lab', runnerStatus: 'ready', runnerVersion: '1', platform: 'linux', architecture: 'x64', lastSeenAt: '' }],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    const button = (name: string) => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((item) => item.textContent?.trim() === name || item.getAttribute('aria-label') === name)!
    try {
      await act(async () => root.render(<NewChatModal />))
      act(() => button('Home lab').click())
      button('Browse').focus()
      await act(async () => button('Browse').click())
      const browser = document.body.querySelector<HTMLElement>('[role="dialog"][aria-label="Choose directory on Home lab"]')!
      expect(browser.getAttribute('aria-modal')).toBe('true')
      expect(browser.contains(document.activeElement)).toBe(true)
      await act(async () => button('Cancel').click())
      expect(document.activeElement).toBe(button('Browse'))
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('closes on a backdrop press while idle, returning focus to the workspace when its row menu item has gone', async () => {
    function Harness() { return useAppStore((state) => state.isNewChatModalOpen) ? <NewChatModal /> : null }
    // Opened from a chat row's "New chat in this workspace": the menu item is focused, then closes with its menu.
    const header = document.createElement('div')
    header.setAttribute('data-workspace-id', 'project'); header.setAttribute('role', 'button'); header.tabIndex = 0
    const menuItem = document.createElement('button')
    menuItem.setAttribute('role', 'menuitem')
    const host = document.createElement('div')
    document.body.append(header, menuItem, host)
    const root = createRoot(host)
    menuItem.focus()
    try {
      useAppStore.setState({ isNewChatModalOpen: true, newChatFolderId: 'project', setNewChatModalOpen: originalSetNewChatModalOpen })
      await act(async () => root.render(<Harness />))
      menuItem.remove()
      await act(async () => document.body.querySelector('.uam-overlay')!.dispatchEvent(new MouseEvent('mousedown', { bubbles: true })))
      expect(useAppStore.getState().isNewChatModalOpen).toBe(false)
      expect(document.activeElement).toBe(header)
    } finally { act(() => root.unmount()); host.remove(); header.remove() }
  })

  it('names an unavailable remote computer in words on its card and in the footer', async () => {
    useAppStore.setState({
      executionHosts: [...useAppStore.getState().executionHosts, { id: 'lab', label: 'Home lab', transport: 'ssh', sshAlias: 'lab', runnerStatus: 'uninstalled', runnerVersion: '', platform: 'linux', architecture: 'x64', lastSeenAt: '' }],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<NewChatModal />))
      const card = document.body.querySelector<HTMLButtonElement>('button[aria-label="Home lab"]')!
      expect(document.getElementById(card.getAttribute('aria-describedby')!)?.textContent).toBe('lab. The remote runner is not set up. Open Settings to configure this computer.')
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('names an unavailable selected computer in words in the footer', async () => {
    useAppStore.setState({
      folders: [{ id: 'remote', name: 'Remote', parentId: null, directory: '/srv/remote', executionHostId: 'lab', isExpanded: true, createdAt: new Date() }],
      newChatFolderId: 'remote',
      executionHosts: [...useAppStore.getState().executionHosts, { id: 'lab', label: 'Home lab', transport: 'ssh', sshAlias: 'lab', runnerStatus: 'offline', runnerVersion: '1', platform: 'linux', architecture: 'x64', lastSeenAt: '' }],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<NewChatModal />))
      expect(document.getElementById('new-chat-create-blocked')?.textContent).toBe('The computer is offline. Open Settings to configure this computer.')
    } finally { act(() => root.unmount()); host.remove() }
  })
})
