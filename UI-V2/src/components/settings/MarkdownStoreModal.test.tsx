import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { useAppStore } from '../../store/useAppStore'
import type { MarkdownStoreImportCandidate, MarkdownStoreImportResult } from '../../types/markdownStore'
import { MarkdownStoreModal } from './MarkdownStoreModal'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'

vi.mock('../../utils/appFailure', async (importOriginal) => ({
  ...(await importOriginal() as Record<string, unknown>),
  reportAppFailure: vi.fn(),
  reportAppNotice: vi.fn(),
}));

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true;
(globalThis as typeof globalThis & { ResizeObserver?: typeof ResizeObserver }).ResizeObserver ??= class {
  observe() {}
  unobserve() {}
  disconnect() {}
} as unknown as typeof ResizeObserver


const mounts: { root: ReturnType<typeof createRoot>; container: HTMLDivElement }[] = []
function mountSkills(embedded = false) {
  const container = document.createElement('div')
  document.body.appendChild(container)
  const root = createRoot(container)
  mounts.push({ root, container })
  act(() => root.render(<MarkdownStoreModal embedded={embedded} />))
  return { host: document.body, root }
}
function button(label: string, host: ParentNode = document.body) {
  const found = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((item) => item.getAttribute('aria-label') === label || item.textContent === label)
  expect(found, `Button: ${label}`).toBeTruthy()
  return found!
}
function click(label: string) { act(() => button(label).click()) }
/** Skills open in place from their list row; the preview actions exist only in that detail view. */
function openSkill(title: string) {
  const row = Array.from(document.querySelectorAll<HTMLButtonElement>('.uam-store-row__open')).find((item) => item.textContent?.includes(title))
  expect(row, `Skill row: ${title}`).toBeTruthy()
  act(() => row!.click())
}
function changeField(label: string, value: string) {
  const field = document.querySelector<HTMLInputElement | HTMLTextAreaElement>(`[aria-label="${label}"]`)!
  act(() => {
    const prototype = field.tagName === 'TEXTAREA' ? HTMLTextAreaElement.prototype : HTMLInputElement.prototype
    Object.getOwnPropertyDescriptor(prototype, 'value')!.set!.call(field, value)
    field.dispatchEvent(new Event('input', { bubbles: true }))
  })
}
function escape() {
  const event = new KeyboardEvent('keydown', { key: 'Escape', cancelable: true, bubbles: true })
  act(() => window.dispatchEvent(event))
  return event
}
async function openProviderImports(provider = 'Codex CLI') {
  click('New skill')
  click('Import from provider')
  click(provider)
  await act(async () => { button('Review imports').click(); await Promise.resolve() })
}
async function confirmSave() {
  click('Save skill')
  await act(async () => { button('Overwrite').click(); await Promise.resolve() })
}
afterEach(() => {
  for (const { root, container } of mounts.splice(0)) { act(() => root.unmount()); container.remove() }
})

describe('MarkdownStoreModal', () => {
  beforeEach(() => {
    vi.clearAllMocks()
    useAppStore.setState({
      activeSessionId: 'chat-1',
      markdownStoreDirectory: '/tmp/store',
      markdownStoreLoading: false,
      markdownStoreError: '',
      clearMarkdownStoreError: () => useAppStore.setState({ markdownStoreError: '' }),
      markdownStoreEntries: [
        { id: 'review', title: 'Review code', maker: 'David', review: '', dateCreated: '', dateUpdated: '', preview: 'Find regressions', body: '# Review\n\nFind regressions', favorite: false, sourceProvider: 'codex', sourcePath: '/tmp/codex/review.md', commandName: 'review-code', group: 'Coding', filePath: '/tmp/store/review.uam' },
        { id: 'notes', title: 'Release notes', maker: 'Sam', review: '', dateCreated: '', dateUpdated: '', preview: 'Summarize changes', body: '# Notes', favorite: true, sourceProvider: 'gemini-cli', sourcePath: '/tmp/gemini/notes.md', commandName: 'release-notes', filePath: '/tmp/store/notes.uam' },
      ],
      closeMarkdownStore: vi.fn(),
      refreshMarkdownStore: vi.fn(() => Promise.resolve(true)),
      browseMarkdownStoreDirectory: vi.fn(() => Promise.resolve(null)),
      setMarkdownStoreDirectory: vi.fn(() => Promise.resolve(true)),
      createMarkdownStoreEntry: vi.fn(() => Promise.resolve(true)),
      updateMarkdownStoreEntry: vi.fn(() => Promise.resolve(true)),
      setMarkdownStoreFavorite: vi.fn(() => Promise.resolve(true)),
      browseMarkdownStoreImport: vi.fn(() => Promise.resolve(null)),
      previewMarkdownStoreImports: vi.fn(() => Promise.resolve([])),
      importMarkdownStoreEntries: vi.fn(() => Promise.resolve([])),
      revealMarkdownStoreEntry: vi.fn(() => Promise.resolve(true)),
      editMarkdownStoreEntry: vi.fn(() => Promise.resolve(true)),
      attachMarkdownStoreEntry: vi.fn(),
    })
  })

  it('finds entries by metadata and exposes explicit edit and attach actions', () => {
    const { host } = mountSkills()

    const dialog = host.querySelector('[role="dialog"][aria-label="Skills"]') as HTMLElement
    const create = button('New skill', host)
    expect(dialog.className).toContain('h-[min(780px,90vh)]')
    expect(dialog.querySelector('.overflow-y-auto')).toBeTruthy()
    expect(create.textContent).toBe('New skill')

    const search = host.querySelector('input[aria-label="Search skills"]') as HTMLInputElement
    act(() => {
      const valueSetter = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set
      valueSetter?.call(search, 'regressions')
      search.dispatchEvent(new Event('input', { bubbles: true }))
    })

    expect(host.textContent).toContain('Review code')
    expect(host.textContent).not.toContain('Release notes')
    openSkill('Review code')
    expect(host.querySelector('[aria-label="Skill preview"] h3')?.textContent).toBe('Review code')

    act(() => (host.querySelector('button[aria-label="Open in external editor"]') as HTMLButtonElement)?.click())
    expect(useAppStore.getState().editMarkdownStoreEntry).toHaveBeenCalledWith(expect.objectContaining({ id: 'review' }))

    act(() => (host.querySelector('button[aria-label="Attach to message"]') as HTMLButtonElement)?.click())
    expect(useAppStore.getState().attachMarkdownStoreEntry).toHaveBeenCalledWith('chat-1', expect.objectContaining({ id: 'review' }))
    expect(useAppStore.getState().closeMarkdownStore).toHaveBeenCalledTimes(1)
  })

  it('keeps keyboard focus in the page when a failed read is retried', async () => {
    useAppStore.setState({ markdownStoreEntries: [], markdownStoreError: 'The folder could not be read.', refreshMarkdownStore: vi.fn(() => new Promise<boolean>(() => {})) })
    const { host } = mountSkills()
    const retry = button('Retry', host)
    retry.focus()
    await act(async () => retry.click())
    expect(document.activeElement?.getAttribute('aria-label')).toBe('Search skills')
  })

  it('keeps the preview and actions on the visible filtered entry', () => {
    const { host } = mountSkills()

    openSkill('Review code')
    click('Back to skills')
    const search = host.querySelector('input[aria-label="Search skills"]') as HTMLInputElement
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(search, 'Release notes')
      search.dispatchEvent(new Event('input', { bubbles: true }))
    })
    openSkill('Release notes')

    expect(host.querySelector('button[aria-label="Edit Release notes in app"]')).toBeTruthy()
    act(() => (host.querySelector('button[aria-label="Attach to message"]') as HTMLButtonElement).click())
    expect(useAppStore.getState().attachMarkdownStoreEntry).toHaveBeenCalledWith(
      'chat-1',
      expect.objectContaining({ id: 'notes' }),
    )
  })

  it('configures an unconfigured store from its warning and leaves cancellation unchanged', async () => {
    const browse = vi.fn<() => Promise<string | null>>()
      .mockResolvedValueOnce(null)
      .mockResolvedValueOnce('/tmp/new-store')
    useAppStore.setState({
      markdownStoreDirectory: '',
      markdownStoreEntries: [],
      browseMarkdownStoreDirectory: browse,
    })
    const { host } = mountSkills()

    const choose = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Choose folder')
    expect(choose).toBeTruthy()
    // Creating is not offered until a folder exists, so the library toolbar is absent.
    expect(Array.from(host.querySelectorAll('button')).some((item) => item.textContent === 'New skill')).toBe(false)

    await act(async () => { choose?.click(); await Promise.resolve() })
    expect(useAppStore.getState().setMarkdownStoreDirectory).not.toHaveBeenCalled()
    expect(useAppStore.getState().refreshMarkdownStore).not.toHaveBeenCalled()

    await act(async () => { choose?.click(); await Promise.resolve(); await Promise.resolve() })
    expect(useAppStore.getState().setMarkdownStoreDirectory).toHaveBeenCalledWith('/tmp/new-store')
    expect(useAppStore.getState().refreshMarkdownStore).toHaveBeenCalledTimes(1)
  })

  it('names the step that failed when the folder changes but the library does not load', async () => {
    useAppStore.setState({
      markdownStoreEntries: [],
      browseMarkdownStoreDirectory: vi.fn(() => Promise.resolve('/tmp/new-store')),
      refreshMarkdownStore: vi.fn(() => Promise.resolve(false)),
      markdownStoreDirectory: '',
    })
    useAppStore.setState({ setMarkdownStoreDirectory: vi.fn((directory: string) => { useAppStore.setState({ markdownStoreDirectory: directory }); return Promise.resolve(true) }) })
    const { host } = mountSkills()
    await act(async () => { Array.from(host.querySelectorAll('button')).find((item) => item.textContent === 'Choose folder')!.click() })
    const alert = host.querySelector('[role="alert"]')!
    expect(alert.textContent).toContain('Skills did not load')
    expect(alert.textContent).not.toContain('Could not set the Skills folder')
  })

  it('filters by favorites and provider and updates favorites inline', async () => {
    const { host } = mountSkills()

    const pickFilter = (option: string) => {
      act(() => (host.querySelector('button[role="combobox"][aria-label="Filter skills"]') as HTMLButtonElement).click())
      act(() => Array.from(document.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((item) => item.textContent === option)!.click())
    }
    pickFilter('Pinned')
    expect(host.textContent).toContain('Release notes')
    expect(host.textContent).not.toContain('Review code')
    pickFilter('Source: codex')
    expect(host.textContent).toContain('Review code')
    expect(host.textContent).not.toContain('Release notes')
    // Folders are chosen in the nav, not the filter menu.
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('.uam-store-nav__item')).find((item) => item.textContent?.includes('Coding'))!.click())
    expect(host.textContent).toContain('Review code')
    expect(host.textContent).not.toContain('Release notes')

    const favorite = host.querySelector('[aria-label="Pin Review code"]') as HTMLElement
    await act(async () => { favorite.dispatchEvent(new MouseEvent('click', { bubbles: true })); await Promise.resolve() })
    expect(useAppStore.getState().setMarkdownStoreFavorite).toHaveBeenCalledWith(expect.objectContaining({ id: 'review' }), true)
  })

  it('disables Save for clean and reverted existing skill drafts', () => {
    const { host } = mountSkills()
    openSkill('Review code')
    click('Edit Review code in app')
    expect(button('Save skill').disabled).toBe(true)
    click('Save skill')
    expect(host.querySelector('[aria-label="Overwrite skill"]')).toBeNull()
    expect(useAppStore.getState().updateMarkdownStoreEntry).not.toHaveBeenCalled()
    changeField('Entry title', 'Review changed')
    expect(button('Save skill').disabled).toBe(false)
    changeField('Entry title', 'Review code')
    expect(button('Save skill').disabled).toBe(true)
    click('Cancel')
    expect(host.querySelector('[aria-label="Unsaved skill changes"]')).toBeNull()
    expect(host.querySelector('[aria-label="Edit skill"]')).toBeNull()
  })

  it('edits with preview, saves atomically through the store, and keeps failed edits open', async () => {
    const update = vi.fn().mockResolvedValueOnce(false).mockResolvedValueOnce(true)
    useAppStore.setState({ updateMarkdownStoreEntry: update })
    const { host } = mountSkills()

    openSkill('Review code')
    act(() => (host.querySelector('button[aria-label="Edit Review code in app"]') as HTMLButtonElement)?.click())
    const title = host.querySelector('input[aria-label="Entry title"]') as HTMLInputElement
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(title, 'Review carefully')
      title.dispatchEvent(new Event('input', { bubbles: true }))
    })
    const group = host.querySelector('input[aria-label="Entry group"]') as HTMLInputElement
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(group, 'Coding / Review')
      group.dispatchEvent(new Event('input', { bubbles: true }))
    })
    act(() => Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Preview')?.click())
    expect(host.textContent).toContain('Find regressions')
    // The editor preview uses the reader's Markdown scope, which restores list numbers and bullets.
    expect(host.querySelector('fieldset .uam-store-markdown')?.textContent).toContain('Find regressions')

    await confirmSave()
    expect(update).toHaveBeenCalledWith(expect.objectContaining({ id: 'review' }), expect.objectContaining({ title: 'Review carefully', group: 'Coding / Review' }))
    expect(host.querySelector('input[aria-label="Entry title"]')).toBeTruthy()
    await confirmSave()
    expect(host.querySelector('input[aria-label="Entry title"]')).toBeFalsy()
  })

  it('keeps Escape and save errors inside the active editor dialog', async () => {
    const update = vi.fn(async () => {
      useAppStore.setState({ markdownStoreError: 'Disk is read only.' })
      return false
    })
    useAppStore.setState({ updateMarkdownStoreEntry: update })
    const { host } = mountSkills()

    openSkill('Review code')
    const editTrigger = host.querySelector('button[aria-label="Edit Review code in app"]') as HTMLButtonElement
    act(() => {
      editTrigger.focus()
      editTrigger.click()
    })
    const editor = host.querySelector('[role="group"][aria-label="Edit skill"]') as HTMLElement
    expect(editor).toBeTruthy()
    expect(editor.contains(document.activeElement)).toBe(true)
    changeField('Entry title', 'Changed review')
    await confirmSave()
    expect(reportAppFailure).toHaveBeenLastCalledWith('Skills action failed.', 'Disk is read only.')

    changeField('Entry title', 'Review code')
    act(() => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' })))
    expect(useAppStore.getState().closeMarkdownStore).not.toHaveBeenCalled()
    expect(host.querySelector('[role="group"][aria-label="Edit skill"]')).toBeNull()
    expect(host.querySelector('[role="dialog"][aria-label="Skills"]')).toBeTruthy()
    expect(document.activeElement).toBe(editTrigger)
  })

  it('previews imports and requires an explicit collision action', async () => {
    const preview = vi.fn(() => Promise.resolve([
      { id: 'one', title: 'Review code', maker: '', review: '', preview: 'Preview', sourceProvider: 'codex', sourcePath: '/tmp/source.md', supported: true, validationError: '', collisionPath: '/tmp/store/review.uam' },
      { id: 'bad', title: '', maker: '', review: '', preview: '', sourceProvider: 'codex', sourcePath: '/tmp/source.exe', supported: false, validationError: 'Unsupported file type', collisionPath: '' },
    ]))
    const importEntries = vi.fn(() => Promise.resolve([{ sourcePath: '/tmp/source.md', status: 'imported' as const, message: 'Imported' }]))
    useAppStore.setState({ previewMarkdownStoreImports: preview, importMarkdownStoreEntries: importEntries })
    const { host } = mountSkills()

    const importTrigger = button('New skill')
    await openProviderImports()
    expect(host.querySelector('[data-import-candidates]')).toBeTruthy()
    expect(host.textContent).toContain('Unsupported file type')
    expect((host.querySelector('[role="group"][aria-label="Import skills"]') as HTMLElement).contains(document.activeElement)).toBe(true)

    act(() => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' })))
    expect(useAppStore.getState().closeMarkdownStore).not.toHaveBeenCalled()
    expect(host.querySelector('[role="group"][aria-label="Import skills"]')).toBeNull()
    expect(host.querySelector('[role="dialog"][aria-label="Skills"]')).toBeTruthy()
    expect(document.activeElement).toBe(importTrigger)

    await openProviderImports()
    act(() => (host.querySelector('button[role="combobox"][aria-label^="If “"]') as HTMLButtonElement).click())
    act(() => Array.from(document.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((item) => item.textContent === 'Keep both')!.click())
    await act(async () => { Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Import selected')?.click(); await new Promise((resolve) => setTimeout(resolve, 0)) })
    expect(importEntries).toHaveBeenCalledWith([{ sourceProvider: 'codex', sourcePath: '/tmp/source.md', conflictAction: 'separate' }])
  })

  it('clears a previous workflow error before creating another skill', () => {
    useAppStore.setState({ markdownStoreError: 'Previous save failed.' })
    const { host } = mountSkills()

    click('New skill')
    click('Create')

    expect(host.querySelector('[role="group"][aria-label="Create skill"]')).toBeTruthy()
    expect(useAppStore.getState().markdownStoreError).toBe('')
  })

  it('clears stale edit and import errors while keeping import failures in the active preview', async () => {
    const candidate = { id: 'one', title: 'One', maker: '', review: '', preview: '', sourceProvider: 'codex', sourcePath: '/tmp/one.md', supported: true, validationError: '', collisionPath: '' }
    useAppStore.setState({
      markdownStoreError: 'Previous workflow failed.',
      previewMarkdownStoreImports: vi.fn(() => Promise.resolve([candidate])),
      importMarkdownStoreEntries: vi.fn(async () => {
        useAppStore.setState({ markdownStoreError: 'Import failed.' })
        return []
      }),
    })
    const { host } = mountSkills()

    openSkill('Review code')
    act(() => (host.querySelector('button[aria-label="Edit Review code in app"]') as HTMLButtonElement).click())
    let child = host.querySelector('[role="group"][aria-label="Edit skill"]') as HTMLElement
    expect(useAppStore.getState().markdownStoreError).toBe('')
    act(() => useAppStore.setState({ markdownStoreError: 'Edit failed.' }))
    expect(reportAppFailure).toHaveBeenLastCalledWith('Skills action failed.', 'Edit failed.')
    act(() => Array.from(child.querySelectorAll('button')).find((button) => button.textContent === 'Cancel')?.click())
    expect(useAppStore.getState().markdownStoreError).toBe('')

    act(() => useAppStore.setState({ markdownStoreError: 'Another stale error.' }))
    click('Back to skills')
    await openProviderImports()
    child = host.querySelector('[role="group"][aria-label="Import skills"]') as HTMLElement
    expect(useAppStore.getState().markdownStoreError).toBe('')

    await act(async () => {
      Array.from(child.querySelectorAll('button')).find((button) => button.textContent === 'Import selected')?.click()
      await Promise.resolve()
    })
    child = host.querySelector('[role="group"][aria-label="Import skills"]') as HTMLElement
    expect(reportAppFailure).toHaveBeenLastCalledWith('Skills action failed.', 'Import failed.')
    act(() => Array.from(child.querySelectorAll('button')).find((button) => button.textContent === 'Cancel')?.click())
    expect(useAppStore.getState().markdownStoreError).toBe('')
    expect(host.querySelector('[role="group"][aria-label="Import skills"]')).toBeNull()
  })

  it('keeps a long import preview usable and shows skipped results inside it', async () => {
    const candidates = Array.from({ length: 40 }, (_, index) => ({
      id: `skill-${index}`,
      title: `Skill ${index}`,
      maker: '',
      review: '',
      preview: '',
      sourceProvider: 'codex',
      sourcePath: `/tmp/skill-${index}.md`,
      supported: true,
      validationError: '',
      collisionPath: `/tmp/store/skill-${index}.uam`,
    }))
    useAppStore.setState({
      previewMarkdownStoreImports: vi.fn(() => Promise.resolve(candidates)),
      importMarkdownStoreEntries: vi.fn(() => Promise.resolve(candidates.map((candidate) => ({
        sourcePath: candidate.sourcePath,
        status: 'skipped' as const,
        message: 'Already exists',
      })))),
    })
    const { host } = mountSkills()

    await openProviderImports()
    const preview = host.querySelector('[role="group"][aria-label="Import skills"]') as HTMLElement
    expect(preview).toBeTruthy()
    expect(preview.querySelector('[data-step-scroll]')?.className).toContain('overflow-y-auto')
    expect(preview.querySelector('[data-import-candidates]')?.className).toContain('min-h-0')
    expect(preview.querySelector('.uam-set-field__label')?.textContent).toBe('If “Skill 0” exists')
    expect(preview.querySelector('[role="combobox"][aria-label="If “Skill 39” exists"]')).toBeTruthy()

    await act(async () => {
      Array.from(preview.querySelectorAll('button')).find((button) => button.textContent === 'Import selected')?.click()
      await Promise.resolve()
    })
    expect(host.querySelector('[role="group"][aria-label="Import skills"]')).toBeNull()
    expect(reportAppNotice).toHaveBeenCalledOnce()
    expect(reportAppNotice).toHaveBeenCalledWith('Skipped 40 skills, already in the library.', 'info', { detail: expect.stringContaining('“Skill 0”, “Skill 1”') })
  })

  it('keeps the most recently requested import preview', async () => {
    let resolveProvider: (value: MarkdownStoreImportCandidate[]) => void = () => {}
    let resolveFile: (value: MarkdownStoreImportCandidate[]) => void = () => {}
    useAppStore.setState({
      browseMarkdownStoreImport: vi.fn(() => Promise.resolve('/tmp/recent.md')),
      previewMarkdownStoreImports: vi.fn((options) => new Promise<MarkdownStoreImportCandidate[]>((resolve) => {
        if (options.includeProviders) resolveProvider = resolve
        else resolveFile = resolve
      })),
    })
    const { host } = mountSkills()

    await openProviderImports()
    click('Back')
    await act(async () => { button('Import file').click(); await Promise.resolve() })
    await act(async () => {
      resolveFile([{ id: 'recent', title: 'Recent file', maker: '', review: '', preview: '', sourceProvider: 'file', sourcePath: '/tmp/recent.md', supported: true, validationError: '', collisionPath: '' }])
      await Promise.resolve()
    })
    expect(host.textContent).toContain('Recent file')

    await act(async () => {
      resolveProvider([{ id: 'stale', title: 'Stale provider skill', maker: '', review: '', preview: '', sourceProvider: 'provider', sourcePath: '/tmp/stale.md', supported: true, validationError: '', collisionPath: '' }])
      await Promise.resolve()
    })
    expect(host.textContent).toContain('Recent file')
    expect(host.textContent).not.toContain('Stale provider skill')
  })

  it('saves an entry only once before the submitting state rerenders', async () => {
    const finishes: Array<(ok: boolean) => void> = []
    const update = vi.fn(() => new Promise<boolean>((resolve) => finishes.push(resolve)))
    useAppStore.setState({ updateMarkdownStoreEntry: update })
    const { host } = mountSkills()
    openSkill('Review code')
    act(() => (host.querySelector('button[aria-label="Edit Review code in app"]') as HTMLButtonElement).click())
    changeField('Entry title', 'Changed review')
    click('Save skill')
    expect(update).not.toHaveBeenCalled()
    const save = button('Overwrite')

    act(() => {
      save.click()
      save.click()
    })

    expect(update).toHaveBeenCalledTimes(1)
    await act(async () => {
      finishes.forEach((finish) => finish(false))
      await Promise.resolve()
    })

  })

  it('runs an import only once before the importing state rerenders', async () => {
    const finishes: Array<(results: MarkdownStoreImportResult[]) => void> = []
    const importEntries = vi.fn(() => new Promise<MarkdownStoreImportResult[]>((resolve) => finishes.push(resolve)))
    useAppStore.setState({
      previewMarkdownStoreImports: vi.fn(() => Promise.resolve([
        { id: 'one', title: 'One', maker: '', review: '', preview: '', sourceProvider: 'file', sourcePath: '/tmp/one.md', supported: true, validationError: '', collisionPath: '' },
      ])),
      browseMarkdownStoreImport: vi.fn(() => Promise.resolve('/tmp/one.md')),
      importMarkdownStoreEntries: importEntries,
    })
    const { host } = mountSkills()
    click('New skill')
    await act(async () => { button('Import file').click(); await Promise.resolve() })
    const run = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Import selected') as HTMLButtonElement

    act(() => {
      run.click()
      run.click()
    })

    expect(importEntries).toHaveBeenCalledTimes(1)
    await act(async () => {
      finishes.forEach((finish) => finish([]))
      await Promise.resolve()
    })

  })

  it('embeds the library, loads real store data, and keeps Add as four choices', async () => {
    const { host } = mountSkills(true)
    await act(async () => { await Promise.resolve() })
    expect(useAppStore.getState().refreshMarkdownStore).toHaveBeenCalledTimes(1)
    const region = host.querySelector('[role="region"][aria-label="Skills"]')!
    expect(region.hasAttribute('aria-modal')).toBe(false)
    expect(region.className).toContain('min-h-0')
    expect(host.querySelector('[role="dialog"]')).toBeNull()
    expect(host.querySelector('[aria-label="Close skills"]')).toBeNull()
    expect(host.querySelector('[aria-label="Search skills"]')?.closest('.uam-field')).toBeTruthy()
    expect(escape().defaultPrevented).toBe(false)
    expect(useAppStore.getState().closeMarkdownStore).not.toHaveBeenCalled()
    click('New skill')
    const choices = host.querySelector('[aria-label="Add skill choices"]') as HTMLElement
    expect(choices.className).toContain('grid')
    expect(Array.from(choices.querySelectorAll('button')).map((item) => item.getAttribute('aria-label'))).toEqual(['Create', 'Import from provider', 'Import file', 'Import folder'])
    for (const choice of choices.querySelectorAll('button')) {
      expect(choice.querySelector('svg')).toBeTruthy()
    }
    expect(escape().defaultPrevented).toBe(true)
    expect(host.querySelector('[role="dialog"]')).toBeNull()
    expect(document.activeElement).toBe(button('New skill'))
  })

  it('slides the library out inert while a step is open, keeping it mounted', async () => {
    const { host } = mountSkills(true)
    await act(async () => { await Promise.resolve() })
    const library = host.querySelector('.uam-skills-library') as HTMLElement
    const search = host.querySelector('[aria-label="Search skills"]')
    expect(library.hasAttribute('data-away')).toBe(false)
    expect(library.hasAttribute('inert')).toBe(false)
    click('New skill')
    expect(library.hasAttribute('data-away')).toBe(true)
    expect(library.hasAttribute('inert')).toBe(true)
    expect(library.getAttribute('aria-hidden')).toBe('true')
    expect(host.querySelector('.uam-skills-library')).toBe(library)
    expect(host.querySelector('[aria-label="Search skills"]')).toBe(search)
    expect(host.querySelector('.uam-skills-step')).toBeTruthy()
    // The folder nav stays visible and usable beside the step; only the list slides away.
    expect(host.querySelector('[aria-label="Skill folders"]')).toBeTruthy()
    expect(escape().defaultPrevented).toBe(true)
    expect(library.hasAttribute('data-away')).toBe(false)
    expect(library.hasAttribute('inert')).toBe(false)
    expect(document.activeElement).toBe(button('New skill'))
  })

  it('renders nested folders in the nav and keeps all preview actions outside long content', () => {
    const entry = useAppStore.getState().markdownStoreEntries[0]
    useAppStore.setState({ markdownStoreEntries: [{ ...entry, group: 'Coding/Review/Safety', body: '# Review\n\n' + 'Long content\n'.repeat(300) }] })
    const { host } = mountSkills()
    const folders = host.querySelector('[aria-label="Skill folders"]')!
    // All skills, Coding, Review, Safety; the two parents are expanded by default.
    expect(folders.querySelectorAll('.uam-store-nav__item').length).toBe(4)
    expect(folders.querySelectorAll('button[aria-expanded="true"]').length).toBe(2)
    act(() => (folders.querySelector('button[aria-label="Collapse Coding"]') as HTMLButtonElement).click())
    expect(folders.querySelectorAll('.uam-store-nav__item').length).toBe(2)
    act(() => (folders.querySelector('button[aria-label="Expand Coding"]') as HTMLButtonElement).click())
    act(() => Array.from(folders.querySelectorAll<HTMLButtonElement>('.uam-store-nav__item')).find((item) => item.textContent?.includes('Safety'))!.click())
    expect(folders.querySelector('[aria-current="true"]')?.textContent).toContain('Safety')
    openSkill('Review code')
    const preview = host.querySelector('[aria-label="Skill preview"]')!
    // Back plus the four preview actions sit in the toolbar; the body scrolls beneath it.
    expect(preview.children[0].querySelectorAll('button').length).toBe(5)
    expect(preview.children[1].className).toContain('overflow-y-auto')
    expect(preview.children[1].querySelector('[aria-label="Attach to message"]')).toBeNull()
  })

  it('guards dirty edits on Escape and Cancel, then confirms overwrite before saving', async () => {
    const { host } = mountSkills()
    openSkill('Review code')
    click('Edit Review code in app')
    changeField('Entry Markdown body', 'Authored replacement')
    const unload = new Event('beforeunload', { cancelable: true })
    window.dispatchEvent(unload)
    expect(unload.defaultPrevented).toBe(true)
    escape()
    expect(host.querySelector('[aria-label="Unsaved skill changes"]')).toBeTruthy()
    expect(useAppStore.getState().closeMarkdownStore).not.toHaveBeenCalled()
    click('Keep editing')
    expect((host.querySelector('textarea') as HTMLTextAreaElement).value).toBe('Authored replacement')
    click('Cancel')
    click('Save & close')
    expect(host.querySelector('[aria-label="Overwrite skill"]')).toBeTruthy()
    expect(useAppStore.getState().updateMarkdownStoreEntry).not.toHaveBeenCalled()
    await act(async () => { button('Overwrite').click(); await Promise.resolve() })
    expect(useAppStore.getState().updateMarkdownStoreEntry).toHaveBeenCalledWith(expect.objectContaining({ id: 'review' }), expect.objectContaining({ body: 'Authored replacement' }))
    expect(host.querySelector('[aria-label="Edit skill"]')).toBeNull()
    const afterSave = new Event('beforeunload', { cancelable: true })
    window.dispatchEvent(afterSave)
    expect(afterSave.defaultPrevented).toBe(false)
  })

  it('never redirects an existing edit to another entry after a store refresh', async () => {
    const { host } = mountSkills()
    openSkill('Review code')
    const target = useAppStore.getState().markdownStoreEntries[0]
    click('Edit Review code in app')
    changeField('Entry Markdown body', 'Keep on the original path')
    act(() => useAppStore.setState({ markdownStoreEntries: useAppStore.getState().markdownStoreEntries.slice(1) }))
    await confirmSave()
    expect(useAppStore.getState().updateMarkdownStoreEntry).toHaveBeenCalledWith(target, expect.objectContaining({ body: 'Keep on the original path' }))
    expect(useAppStore.getState().createMarkdownStoreEntry).not.toHaveBeenCalled()
    expect(host.querySelector('[aria-label="Edit skill"]')).toBeNull()
  })

  it('creates through the store and retains rejected new drafts until explicitly discarded', async () => {
    useAppStore.setState({ createMarkdownStoreEntry: vi.fn().mockRejectedValueOnce(new Error('Disk full')).mockResolvedValueOnce(true) })
    const { host } = mountSkills()
    click('New skill'); click('Create')
    expect(button('Save skill').disabled).toBe(true)
    changeField('Entry title', 'New skill')
    changeField('Entry Markdown body', 'New body')
    expect(button('Save skill').disabled).toBe(false)
    await act(async () => { button('Save skill').click(); await Promise.resolve() })
    expect(reportAppFailure).toHaveBeenLastCalledWith('Skills action failed.', 'Disk full')
    expect((host.querySelector('textarea') as HTMLTextAreaElement).value).toBe('New body')
    click('Cancel'); click('Keep editing')
    await act(async () => { button('Save skill').click(); await Promise.resolve() })
    expect(useAppStore.getState().createMarkdownStoreEntry).toHaveBeenCalledWith({ title: 'New skill', maker: '', review: '', body: 'New body', group: '' })
    expect(host.querySelector('[aria-label="Create skill"]')).toBeNull()
    click('New skill'); click('Create'); changeField('Entry title', 'Discard me'); click('Cancel'); click('Discard')
    expect(host.querySelector('[aria-label="Create skill"]')).toBeNull()
    expect(useAppStore.getState().createMarkdownStoreEntry).toHaveBeenCalledTimes(2)
  })

  it('asks before the close button discards an unsaved skill draft', async () => {
    const close = useAppStore.getState().closeMarkdownStore
    const { host } = mountSkills()
    click('New skill'); click('Create'); changeField('Entry title', 'Draft skill'); changeField('Entry Markdown body', 'Draft body')
    click('Close skills')
    expect(close).not.toHaveBeenCalled()
    expect(host.querySelector('[aria-label="Unsaved skill changes"]')).toBeTruthy()
    click('Keep editing')
    expect((host.querySelector('textarea') as HTMLTextAreaElement).value).toBe('Draft body')
    // Keep editing cancels the leave, so a later plain discard stays in the dialog.
    click('Cancel'); click('Discard')
    expect(close).not.toHaveBeenCalled()
    click('New skill'); click('Create'); changeField('Entry title', 'Saved skill'); changeField('Entry Markdown body', 'Saved body')
    click('Close skills')
    await act(async () => { button('Save & close').click(); await Promise.resolve() })
    expect(useAppStore.getState().createMarkdownStoreEntry).toHaveBeenCalledWith({ title: 'Saved skill', maker: '', review: '', body: 'Saved body', group: '' })
    expect(close).toHaveBeenCalledTimes(1)
    click('New skill'); click('Create'); changeField('Entry title', 'Thrown away')
    click('Close skills'); click('Discard')
    expect(close).toHaveBeenCalledTimes(2)
    expect(useAppStore.getState().createMarkdownStoreEntry).toHaveBeenCalledTimes(1)
  })

  it('leaves after Overwrite when Save & close edits an existing skill, and Escape cancels the leave', async () => {
    const close = useAppStore.getState().closeMarkdownStore
    const { host } = mountSkills()
    openSkill('Review code')
    click('Edit Review code in app')
    changeField('Entry title', 'Review code v2')
    click('Close skills')
    escape()
    // Escape on the prompt keeps editing and forgets the leave.
    expect(host.querySelector('[aria-label="Unsaved skill changes"]')).toBeNull()
    expect((host.querySelector('input[aria-label="Entry title"]') as HTMLInputElement).value).toBe('Review code v2')
    // A later plain Cancel and Discard only closes the editor, because Escape dropped the leave.
    click('Cancel'); click('Discard')
    expect(host.querySelector('input[aria-label="Entry title"]')).toBeNull()
    expect(close).not.toHaveBeenCalled()
    click('Edit Review code in app')
    changeField('Entry title', 'Review code v2')
    click('Close skills')
    click('Save & close')
    expect(host.querySelector('[aria-label="Overwrite skill"]')).toBeTruthy()
    expect(close).not.toHaveBeenCalled()
    await act(async () => { button('Overwrite').click(); await Promise.resolve() })
    expect(useAppStore.getState().updateMarkdownStoreEntry).toHaveBeenCalledWith(expect.objectContaining({ id: 'review' }), expect.objectContaining({ title: 'Review code v2' }))
    expect(close).toHaveBeenCalledTimes(1)
  })

  it('keeps the draft and stays open when saving before leaving fails', async () => {
    useAppStore.setState({ createMarkdownStoreEntry: vi.fn(() => Promise.resolve(false)) })
    const close = useAppStore.getState().closeMarkdownStore
    const { host } = mountSkills()
    click('New skill'); click('Create'); changeField('Entry title', 'Draft skill'); changeField('Entry Markdown body', 'Draft body')
    click('Close skills')
    await act(async () => { button('Save & close').click(); await Promise.resolve() })
    expect(close).not.toHaveBeenCalled()
    expect((host.querySelector('textarea') as HTMLTextAreaElement).value).toBe('Draft body')
    // The failed leave is forgotten: a later Cancel and Discard only closes the editor.
    click('Cancel'); click('Discard')
    expect(close).not.toHaveBeenCalled()
  })

  it('filters all five native provider names without rewriting import source identities', async () => {
    const providers = [
      ['Gemini CLI', 'gemini-cli'], ['Codex CLI', 'codex'], ['Claude Code', 'claude-code'], ['OpenCode', 'opencode'], ['GitHub Copilot CLI', 'github-copilot'],
    ]
    const candidates = providers.map(([, sourceProvider]) => ({ id: sourceProvider, title: `${sourceProvider} skill`, maker: '', review: '', preview: '', sourceProvider, sourcePath: `/tmp/${sourceProvider}.md`, supported: true, validationError: '', collisionPath: '' }))
    const importEntries = vi.fn(async (requests: { sourcePath: string }[]) => requests.map((request) => ({ sourcePath: request.sourcePath, status: 'imported' as const, message: 'Imported' })))
    useAppStore.setState({ previewMarkdownStoreImports: vi.fn(async () => candidates), importMarkdownStoreEntries: importEntries })
    const { host } = mountSkills()
    for (const [label, sourceProvider] of providers) {
      await openProviderImports(label)
      const candidateList = host.querySelector('[data-import-candidates]')!
      expect(candidateList.querySelectorAll('input').length).toBe(1)
      expect(candidateList.textContent).toContain(`${sourceProvider} skill`)
      expect(candidateList.querySelector('select')).toBeNull()
      await act(async () => { button('Import selected').click(); await Promise.resolve() })
      expect(importEntries).toHaveBeenLastCalledWith([{ sourceProvider, sourcePath: `/tmp/${sourceProvider}.md`, conflictAction: 'skip' }])
    }
    expect(useAppStore.getState().previewMarkdownStoreImports).toHaveBeenCalledWith({ includeProviders: true })
  })

  it('keeps partial import failures available without retrying successful items', async () => {
    const candidates = ['one', 'two'].map((id) => ({ id, title: id, maker: '', review: '', preview: '', sourceProvider: 'codex', sourcePath: `/tmp/${id}.md`, supported: true, validationError: '', collisionPath: '' }))
    const importEntries = vi.fn().mockResolvedValueOnce([
      { sourcePath: '/tmp/one.md', status: 'imported', message: 'Imported one' },
      { sourcePath: '/tmp/two.md', status: 'error', message: 'Permission denied' },
    ]).mockResolvedValueOnce([{ sourcePath: '/tmp/two.md', status: 'imported', message: 'Imported two' }])
    useAppStore.setState({ previewMarkdownStoreImports: vi.fn(async () => candidates), importMarkdownStoreEntries: importEntries })
    const { host } = mountSkills()
    await openProviderImports()
    await act(async () => { button('Import selected').click(); await Promise.resolve() })
    expect(host.querySelector('[role="group"][aria-label="Import skills"]')).toBeTruthy()
    expect(reportAppFailure).toHaveBeenCalledWith('Could not import “two”. Permission denied', 'Imported “one”.')
    expect(reportAppFailure).toHaveBeenCalledOnce()
    expect(reportAppNotice).not.toHaveBeenCalled()
    expect(host.querySelectorAll('[data-import-candidates] input').length).toBe(1)
    await act(async () => { button('Import selected').click(); await Promise.resolve() })
    expect(importEntries).toHaveBeenLastCalledWith([{ sourceProvider: 'codex', sourcePath: '/tmp/two.md', conflictAction: 'skip' }])
    expect(host.querySelector('[aria-label="Import skills"]')).toBeNull()
  })

  it('names every failed skill and its reason in one notice', async () => {
    const candidates = ['one', 'two', 'three', 'four', 'five'].map((id) => ({ id, title: id, maker: '', review: '', preview: '', sourceProvider: 'codex', sourcePath: `/tmp/${id}.md`, supported: true, validationError: '', collisionPath: '' }))
    useAppStore.setState({ previewMarkdownStoreImports: vi.fn(async () => candidates), importMarkdownStoreEntries: vi.fn(async () => candidates.map(({ id, sourcePath }) => id === 'one' ? { sourcePath, status: 'imported' as const, message: '' } : { sourcePath, status: 'error' as const, message: 'Cannot be read.' })) })
    mountSkills()
    await openProviderImports()
    await act(async () => { button('Import selected').click(); await Promise.resolve() })
    expect(reportAppFailure).toHaveBeenCalledOnce()
    expect(reportAppFailure).toHaveBeenCalledWith('Could not import 4 of 5 skills. “two”: Cannot be read. “three”: Cannot be read. “four”: Cannot be read. And 1 more.', expect.stringMatching(/“five”: Cannot be read\. Imported “one”\.$/))
    expect(reportAppNotice).not.toHaveBeenCalled()
  })

  it('ignores a native picker result after its chooser closes and preserves picker cancellation', async () => {
    let resolvePicker: (path: string | null) => void = () => {}
    const browse = vi.fn(() => new Promise<string | null>((resolve) => { resolvePicker = resolve }))
    useAppStore.setState({ browseMarkdownStoreImport: browse })
    const { host } = mountSkills()
    click('New skill'); click('Import folder'); click('Back')
    await act(async () => { resolvePicker('/tmp/stale-folder'); await Promise.resolve() })
    expect(useAppStore.getState().previewMarkdownStoreImports).not.toHaveBeenCalled()
    expect(host.querySelector('[aria-label="Import skills"]')).toBeNull()
    click('New skill'); click('Import file')
    await act(async () => { resolvePicker(null); await Promise.resolve() })
    expect(useAppStore.getState().previewMarkdownStoreImports).not.toHaveBeenCalled()
    expect(button('Import file').disabled).toBe(false)
    expect(reportAppFailure).not.toHaveBeenCalled()
  })

})
