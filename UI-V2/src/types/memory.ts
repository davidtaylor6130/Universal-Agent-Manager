export type MemoryScopeType = 'all' | 'global' | 'folder'
export type MemoryEntryTargetScopeType = 'global' | 'folder'
export type MemoryLevel = 'default' | 'off' | 'readOnly' | 'strict' | 'balanced' | 'open'
export const MEMORY_LEVEL_OPTIONS: Array<{ id: MemoryLevel; label: string; detail: string }> = [
  { id: 'default', label: 'Default', detail: 'Follow the parent chat, or the default setting.' },
  { id: 'off', label: 'Off', detail: 'Do not create automatic memories.' },
  { id: 'readOnly', label: 'Read only', detail: 'Recall existing memories without creating new ones.' },
  { id: 'strict', label: 'Strict', detail: 'Save only critical, high-confidence durable memories.' },
  { id: 'balanced', label: 'Balanced', detail: 'Save useful medium- and high-confidence memories.' },
  { id: 'open', label: 'Open', detail: 'Save every valid, non-sensitive worker candidate.' },
]

export function memoryLevelLabel(level: MemoryLevel): string {
  return MEMORY_LEVEL_OPTIONS.find((option) => option.id === level)?.label ?? level
}

/** The level that applies to the chat now. The app default stands in for Default until the app reports the real one. */
export function memoryLevelInForce(
  chat: { memoryLevel?: MemoryLevel; memoryEnabled?: boolean; memoryLevelInForce?: MemoryLevel },
  appDefault: MemoryLevel,
): MemoryLevel {
  if (chat.memoryLevelInForce) return chat.memoryLevelInForce
  if (chat.memoryEnabled === false) return 'off'
  const selected = chat.memoryLevel ?? 'strict'
  return selected === 'default' ? appDefault : selected
}

export interface MemoryScope {
  scopeType: MemoryScopeType
  folderId: string
  label: string
  rootPath: string
  rootCount?: number
}

/** A location of the combined view whose memories could not be read; the others are still listed. */
export interface MemoryLocationFailure {
  scopeType: MemoryEntryTargetScopeType
  folderId: string
  label: string
  error: string
}

export interface MemoryEntry {
  id: string
  title: string
  category: string
  scope: string
  confidence: string
  sourceChatId: string
  lastObserved: string
  occurrenceCount: number
  preview: string
  filePath: string
  scopeType?: MemoryEntryTargetScopeType
  folderId?: string
  scopeLabel?: string
  rootPath?: string
}

export interface MemoryEntryDraft {
  category: string
  title: string
  memory: string
  evidence: string
  confidence: string
  sourceChatId: string
  targetScopeType?: MemoryEntryTargetScopeType
  targetFolderId?: string
}

export interface MemoryScanCandidate {
  chatId: string
  title: string
  folderId: string
  folderTitle: string
  providerId: string
  messageCount: number
  memoryEnabled: boolean
  memoryLevel: MemoryLevel
  memoryLastProcessedAt: string
  alreadyFullyProcessed: boolean
}
