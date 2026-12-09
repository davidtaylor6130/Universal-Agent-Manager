import { useSyncExternalStore } from 'react'

export type ComposerSelection = { start: number; end: number }
export type ComposerDraftSnapshot = { readonly text: string; readonly selection: ComposerSelection }

/**
 * One composer's draft text and caret, kept outside React state (#1025).
 * Each keystroke notifies subscribers instead of re-rendering ChatView, so the composer input
 * re-renders on its own and ChatView re-renders only when a value it shows changes.
 */
export type ComposerDraftStore = {
  get: () => ComposerDraftSnapshot
  /** Replaces the text (or applies an updater to the current text), and the caret when given. */
  setText: (next: string | ((current: string) => string), selection?: ComposerSelection) => void
  setSelection: (selection: ComposerSelection) => void
  subscribe: (listener: () => void) => () => void
}

export function createComposerDraftStore(text: string): ComposerDraftStore {
  let snapshot: ComposerDraftSnapshot = { text, selection: { start: 0, end: 0 } }
  const listeners = new Set<() => void>()
  const publish = (next: ComposerDraftSnapshot) => {
    if (next.text === snapshot.text && next.selection.start === snapshot.selection.start && next.selection.end === snapshot.selection.end) return
    snapshot = next
    for (const listener of [...listeners]) listener()
  }
  return {
    get: () => snapshot,
    setText: (next, selection) => publish({
      text: typeof next === 'function' ? next(snapshot.text) : next,
      selection: selection ?? snapshot.selection,
    }),
    setSelection: (selection) => publish({ text: snapshot.text, selection }),
    subscribe: (listener) => {
      listeners.add(listener)
      return () => { listeners.delete(listener) }
    },
  }
}

/** The composer input's subscription: re-renders on every text change and on nothing else. */
export function useComposerDraftText(store: ComposerDraftStore): string {
  return useSyncExternalStore(store.subscribe, () => store.get().text)
}

/** A parent's subscription. `select` returns a primitive or the snapshot itself, so unchanged results skip the render. */
export function useComposerDraftSelector<T>(store: ComposerDraftStore, select: (snapshot: ComposerDraftSnapshot) => T): T {
  return useSyncExternalStore(store.subscribe, () => select(store.get()))
}
