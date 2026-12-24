// Which entries a copy changed, so a reader that kept the map it was copied from need not compare thousands of entries.
// Maps are named by number: holding the older map itself would keep every past version alive.
const versions = new WeakMap<object, number>()
const changes = new WeakMap<object, { from: number; keys: ReadonlySet<string> }>()
let lastVersion = 0
const versionOf = (record: object) => {
  let version = versions.get(record)
  if (!version) versions.set(record, version = ++lastVersion)
  return version
}

/** A map copied on its first real change: a patch costs the entries it touches, and an untouched map keeps its identity. */
export function draftRecord<T>(current: Record<string, T>) {
  let next = current
  const keys = new Set<string>()
  const has = (id: string) => Object.prototype.hasOwnProperty.call(next, id)
  const change = (id: string) => {
    if (next === current) changes.set(next = { ...current }, { from: versionOf(current), keys })
    keys.add(id)
    return next
  }
  return {
    get: (id: string): T | undefined => next[id],
    set: (id: string, value: T) => { if (!has(id) || !Object.is(next[id], value)) change(id)[id] = value },
    delete: (id: string) => { if (has(id)) delete change(id)[id] },
    result: () => next,
  }
}

/** The entries that differ between two maps, or undefined when only a full comparison can tell. */
export function changedKeys<T>(previous: Record<string, T>, next: Record<string, T>): Iterable<string> | undefined {
  if (previous === next) return []
  const change = changes.get(next)
  return change?.from === versions.get(previous) ? change?.keys : undefined
}
