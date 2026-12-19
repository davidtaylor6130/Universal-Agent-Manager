import type { AppState } from '../../store/storeTypes'
import type { CliVersionManager, ProviderChatDefaults } from '../../store/cpp/types'
import type { Provider } from '../../types/provider'
import { COPILOT_CLI_PROVIDER_ID, DEFAULT_PROVIDER_ID, providerCapabilities } from '../../utils/providerMetadata'
import { buildCodexReasoningOptions, buildModelOptions, modelCatalogForDefaults, modelOptionFor, reasoningEffortForModel, selectedRuntimeModel } from '../chat/modelOptions'

// New chat policy shared by the dialog and the folder menus' direct creation, so both start a chat the same way.

/** The default provider when it is offered, else the first one offered. */
export function newChatInitialProviderId(providers: readonly Provider[], defaultProviderId: string) {
  return providers.some((provider) => provider.id === defaultProviderId) ? defaultProviderId : providers[0]?.id ?? DEFAULT_PROVIDER_ID
}

/** Structured chat is ruled out by the provider or a confirmed local readiness report; a failed or running check is not. */
export function newChatStructuredBlocked(provider: Provider | undefined, readiness: CliVersionManager['providers'][number] | undefined) {
  const status = readiness?.status ?? 'unknown'
  // A check that failed, timed out or is still running says nothing about whether the CLI runs; launch keeps its own version gate.
  const confirmedUnavailable = status === 'unavailable' && !readiness?.checkError
  return !provider || provider.supportsStructured === false || confirmedUnavailable || ['installing', 'known-incompatible'].includes(status)
}

export function newChatWorkspaceKey(platform: string | undefined, value: string | undefined) {
  const normalized = (value ?? '').trim().replace(/\\/g, '/').replace(/\/+$/, '')
  return platform?.toLowerCase() === 'windows' ? normalized.toLowerCase() : normalized
}

/** The model catalogue the dialog offers for this provider, computer and workspace. */
export function newChatModelCatalog(state: Pick<AppState, 'sessions' | 'providerModelCatalogs' | 'acpBindingBySessionId'>, providerId: string, executionHostId: string, workspace: string, platform: string | undefined) {
  const key = (value: string | undefined) => newChatWorkspaceKey(platform, value)
  const discoverySession = state.sessions.find((session) => !session.temporaryParentChatId && session.providerId === providerId &&
    (session.executionHostId ?? 'local') === executionHostId && key(session.workspaceDirectory) === key(workspace))
  const scopedCatalog = state.providerModelCatalogs.find((catalog) => catalog.providerId === providerId && catalog.executionHostId === executionHostId && key(catalog.workspaceDirectory) === key(workspace))
  const liveBinding = discoverySession ? state.acpBindingBySessionId[discoverySession.id] : undefined
  return modelCatalogForDefaults(scopedCatalog
    ? { ...(liveBinding ?? scopedCatalog),
        availableModels: scopedCatalog.availableModels.length ? scopedCatalog.availableModels : liveBinding?.availableModels ?? [],
        configOptions: liveBinding?.configOptions?.length ? liveBinding.configOptions : scopedCatalog.configOptions,
        modelsLoading: scopedCatalog.modelsLoading,
        modelRefreshError: scopedCatalog.modelRefreshError,
      }
    : liveBinding)
}

/** The offered models and reasoning levels, and the model and effort a new chat is created with (a hidden OpenCode default falls back to Default). */
export function newChatModelChoice(catalog: ReturnType<typeof newChatModelCatalog>, provider: Provider | undefined, providerId: string, modelId: string, reasoningEffort: string, providerDefaults: ProviderChatDefaults | undefined) {
  const modelOptions = buildModelOptions(catalog, modelId, provider, providerId, true, providerDefaults).filter((option) => !option.disabled)
  const selectedModelId = modelOptionFor(modelOptions, modelId).id
  const runtimeEfforts = selectedRuntimeModel(catalog, selectedModelId)?.supportedReasoningEfforts
  const capabilities = providerCapabilities(providerId, provider)
  const reasoningOptions = (capabilities.hasReasoningEffort || (runtimeEfforts?.length ?? 0) > 0) && !(runtimeEfforts?.length === 0)
    ? buildCodexReasoningOptions(catalog, selectedModelId, reasoningEffort, providerId === COPILOT_CLI_PROVIDER_ID ? capabilities.reasoningOptions.map((option) => option.id) : undefined)
    : []
  const effort = reasoningOptions.length === 0 ? '' : reasoningEffortForModel(catalog, selectedModelId, reasoningEffort, providerId === COPILOT_CLI_PROVIDER_ID)
  return { modelOptions, selectedModelId, reasoningOptions, effort }
}
