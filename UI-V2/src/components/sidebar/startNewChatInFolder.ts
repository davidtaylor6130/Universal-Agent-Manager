import { isCompanionContext } from '../../ipc/cefBridge'
import { useAppStore } from '../../store/useAppStore'
import { focusActiveInput } from '../../utils/activeInputFocus'
import { reportAppFailure } from '../../utils/appFailure'
import { providerDisabledOn } from '../../utils/providerMetadata'
import { defaultsForExecutionHost } from '../../utils/settingsScope'
import { newChatInitialProviderId, newChatModelCatalog, newChatModelChoice, newChatStructuredBlocked } from './newChatDefaults'

const inFlight = new Set<string>()
let cancelFocus: (() => void) | null = null

/** Stops a pending composer focus; the next creation also replaces it. */
export function cancelNewChatComposerFocus() {
  cancelFocus?.()
}

/** A fresh chat does not autofocus: focus its composer once it is selected, unless the user acts first. */
function focusCreatedComposer(knownIds: ReadonlySet<string>, folderId: string) {
  cancelNewChatComposerFocus()
  const start = document.activeElement
  let frame = 0
  let frames = 0
  const stop = () => {
    cancelAnimationFrame(frame)
    window.removeEventListener('pointerdown', stop, true)
    window.removeEventListener('keydown', stop, true)
    if (cancelFocus === stop) cancelFocus = null
  }
  const tick = () => {
    const state = useAppStore.getState()
    const created = state.sessions.find((session) => !knownIds.has(session.id) && session.folderId === folderId)
    const focusElsewhere = document.activeElement !== start && document.activeElement !== document.body
    // ponytail: bounded to ~2 s of frames; a native "chat created" event would replace the poll.
    if (focusElsewhere || ++frames > 120 || (created && state.activeSessionId === created.id && focusActiveInput())) return stop()
    frame = requestAnimationFrame(tick)
  }
  window.addEventListener('pointerdown', stop, true)
  window.addEventListener('keydown', stop, true)
  cancelFocus = stop
  frame = requestAnimationFrame(tick)
}

/** A folder's menu starts a blank chat there on this computer; anything that needs a choice or explanation opens New chat. */
export async function startNewChatInFolder(folderId: string): Promise<boolean> {
  if (inFlight.has(folderId)) return false
  const state = useAppStore.getState()
  const openDialog = () => { useAppStore.getState().setNewChatModalOpen(true, folderId); return false }
  const folder = state.folders.find((candidate) => candidate.id === folderId)
  // The companion keeps its own New chat flow; remote and directory-less workspaces need the dialog's choices.
  if (!folder || (folder.executionHostId || 'local') !== 'local' || !folder.directory.trim() || isCompanionContext()) return openDialog()
  const defaults = defaultsForExecutionHost(state, 'local')
  const providers = state.providers.filter((provider) => !providerDisabledOn(state.providerAvailability, provider.id, 'local'))
  const providerId = newChatInitialProviderId(providers, defaults.defaultNewChatProviderId)
  const provider = providers.find((candidate) => candidate.id === providerId)
  // The dialog explains a blocked provider and offers terminal fallback.
  if (newChatStructuredBlocked(provider, state.cliVersionManager.providers.find((item) => item.providerId === providerId))) return openDialog()
  const saved = defaults.providerChatDefaults[providerId]
  const catalog = newChatModelCatalog(state, providerId, 'local', folder.directory, state.executionHosts.find((host) => host.id === 'local')?.platform)
  const { selectedModelId, effort } = newChatModelChoice(catalog, provider, providerId, saved?.modelId ?? '', saved?.reasoningEffort ?? '', saved)
  const knownIds = new Set(state.sessions.map((session) => session.id))
  inFlight.add(folderId)
  try {
    let failure = ''
    const created = await state.addSession('New chat', folderId, providerId, selectedModelId, effort)
      .catch((error: unknown) => { failure = error instanceof Error ? error.message : ''; return false })
    if (!created) {
      reportAppFailure(`Could not create a chat in ${folder.name}.`, failure || 'Choose its options in New chat and try again.')
      return openDialog()
    }
    focusCreatedComposer(knownIds, folderId)
    return true
  } finally {
    inFlight.delete(folderId)
  }
}
