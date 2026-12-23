/**
 * Inline skill tokens: a library skill written as `/command` in the message text.
 * The composer and transcript draw these as pills; native replaces each one in place with the skill's file
 * reference (src/common/provider/attached_skill_resources.cpp keeps the same boundaries). A `/word` that names
 * no library skill is ordinary text and reaches the provider untouched. Every reader goes through
 * findSkillTokens, so the boundaries and the quoted-context cut-off hold for drawing, sending and editing alike.
 */
export type SkillTokenEntry = { filePath: string; title: string; commandName?: string }
export type SkillToken<T extends SkillTokenEntry = SkillTokenEntry> = { start: number; end: number; entry: T }

export function slashName(value: string, fallback = 'skill') {
  return value.toLowerCase().replace(/[^a-z0-9]+/g, '-').replace(/^-+|-+$/g, '') || fallback
}

export function skillCommandName(entry: { commandName?: string; title: string }) {
  return (entry.commandName || slashName(entry.title)).toLowerCase()
}

// Starts the text or follows whitespace or an opening bracket/quote; ends at whitespace, punctuation or the end.
const TOKEN = /(?<=^|[ \t\r\n([{"'])\/([A-Za-z0-9_-]+)(?=$|[ \t\r\n.,;:!?)\]}"'])/g
// A quoted captured block's own `Command: /name` line is authored text, not a request for the skill.
const CAPTURED_COMMAND_LINE = /(?:^|\n)Command: $/

// Where a send appends its quoted context (utils/contextReferences.ts). Everything from there on is quoted data.
const QUOTED_CONTEXT = /(?:^|\n)Referenced context \(quoted snapshot\):\n\{/

/** The text the user wrote: a message without the quoted context a send appends after it. */
export function authoredText(text: string) {
  const quoted = QUOTED_CONTEXT.exec(text)
  return quoted ? text.slice(0, quoted.index) : text
}

export function findSkillTokens<T extends SkillTokenEntry>(fullText: string, entries: readonly T[]): SkillToken<T>[] {
  if (!fullText.includes('/') || entries.length === 0) return []
  // Only authored text names a skill; a `/word` inside a quoted file, message or terminal snapshot never does.
  const text = authoredText(fullText)
  const byCommand = new Map<string, T>()
  for (const entry of entries) {
    const command = skillCommandName(entry)
    if (!byCommand.has(command)) byCommand.set(command, entry)
  }
  const tokens: SkillToken<T>[] = []
  for (const match of text.matchAll(TOKEN)) {
    const entry = byCommand.get(match[1].toLowerCase())
    const start = match.index ?? 0
    if (!entry || CAPTURED_COMMAND_LINE.test(text.slice(Math.max(0, start - 10), start))) continue
    tokens.push({ start, end: start + match[0].length, entry })
  }
  return tokens
}

/** The library skills the text names, once each, in the order first written. */
export function skillEntriesInText<T extends SkillTokenEntry>(text: string, entries: readonly T[]): T[] {
  const seen = new Set<string>()
  return findSkillTokens(text, entries).flatMap(({ entry }) => {
    if (seen.has(entry.filePath)) return []
    seen.add(entry.filePath)
    return [entry]
  })
}

export type SkillTextSegment<T extends SkillTokenEntry> = { text: string; entry?: T }

/** Splits text into plain runs and skill tokens, for drawing tokens as pills. */
export function skillTextSegments<T extends SkillTokenEntry>(text: string, entries: readonly T[]): SkillTextSegment<T>[] {
  const segments: SkillTextSegment<T>[] = []
  let cursor = 0
  const seen = new Set<string>()
  for (const token of findSkillTokens(text, entries)) {
    // Native resolves each skill's first token only; a repeat stays ordinary text, so it is drawn as text.
    if (seen.has(token.entry.filePath)) continue
    seen.add(token.entry.filePath)
    if (token.start > cursor) segments.push({ text: text.slice(cursor, token.start) })
    segments.push({ text: text.slice(token.start, token.end), entry: token.entry })
    cursor = token.end
  }
  if (cursor < text.length || segments.length === 0) segments.push({ text: text.slice(cursor) })
  return segments
}

/** Skill file paths compare equal across separator styles (a sent message keeps native's spelling). */
export function sameSkillPath(left: string, right: string) {
  return left === right || left.replace(/\\/g, '/') === right.replace(/\\/g, '/')
}

/**
 * The skill files an edited message keeps: a skill the original text wrote inline stays only while its token
 * remains; one attached without a token (older messages) stays until its chip is removed.
 */
export function retainedSkillFiles<T extends SkillTokenEntry>(attachments: readonly { id: string; path?: string }[], catalog: readonly T[], originalText: string, editedText: string): string[] {
  return attachments.filter((attachment) => {
    const entry = catalog.find((candidate) => sameSkillPath(candidate.filePath, attachment.path ?? attachment.id))
    if (!entry || findSkillTokens(originalText, [entry]).length === 0) return true
    return findSkillTokens(editedText, [entry]).length > 0
  }).map((attachment) => attachment.id)
}

/** What a send carries: skills written inline in the text, then any still waiting to be written into the draft. */
export function promptSkillEntries<T extends SkillTokenEntry>(text: string, catalog: readonly T[] = [], pending: readonly T[] = []): T[] {
  // Pending entries come first, so a written token returns that same occurrence and send clears exactly it.
  const written = skillEntriesInText(text, [...pending, ...catalog])
  return [...written, ...pending.filter((entry) => !written.some((candidate) => sameSkillPath(candidate.filePath, entry.filePath)))]
}
