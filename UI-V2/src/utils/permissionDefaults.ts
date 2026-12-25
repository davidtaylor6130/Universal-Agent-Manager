import type { ProviderChatDefaults } from '../store/cpp/types'

export type PermissionTier = ProviderChatDefaults['commandSafetyTier']

/** The permission levels a new chat can start with, for Settings and first-time setup. */
export const PERMISSION_DEFAULT_OPTIONS: { id: PermissionTier; label: string; detail: string }[] = [
  { id: 'off', label: 'Ask every time', detail: 'Leave every permission request for you.' },
  { id: 'acceptEdits', label: 'Accept edits', detail: 'Approve workspace file edits; ask for everything else.' },
  { id: 'aiReview', label: 'AI review', detail: 'An AI reviewer decides. Failures and doubts return to you.' },
  { id: 'yolo', label: 'YOLO', detail: 'Automatically approve commands and file changes.' },
]

/** A provider's saved new-chat defaults with every field filled in, so changing one keeps the rest. */
export function completeProviderDefaults(saved: ProviderChatDefaults | undefined, memoryEnabledDefault: boolean): ProviderChatDefaults {
  return {
    modelId: saved?.modelId ?? '',
    reviewerModelId: saved?.reviewerModelId ?? '',
    featurePreference: saved?.featurePreference === 'provider' ? 'provider' : 'uam',
    hiddenModelIds: saved?.hiddenModelIds ?? [],
    hiddenProviderIds: saved?.hiddenProviderIds ?? [],
    approvalMode: saved?.approvalMode ?? 'default',
    commandSafetyTier: saved?.commandSafetyTier ?? 'off',
    memoryLevel: saved?.memoryLevel ?? 'default',
    memoryEnabled: saved?.memoryEnabled ?? memoryEnabledDefault,
    smallModelMode: saved?.smallModelMode ?? false,
    reasoningEffort: saved?.reasoningEffort ?? '',
    serviceTier: saved?.serviceTier ?? '',
  }
}
