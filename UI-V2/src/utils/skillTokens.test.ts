import { describe, expect, it } from 'vitest'
import { authoredText, findSkillTokens, promptSkillEntries, retainedSkillFiles, skillEntriesInText, skillTextSegments } from './skillTokens'
import { captureContextReference, formatContextReferences } from './contextReferences'

const review = { filePath: '/skills/review.md', title: 'Code review', commandName: 'code-review' }
const tests = { filePath: '/skills/tests.md', title: 'Write tests' }
const catalog = [review, tests]

describe('skill tokens', () => {
  it('matches library commands with the same boundaries native uses', () => {
    const text = 'Run (/Code-Review) on a/code-review and /code-reviewer, then /write-tests. /unknown stays text'
    expect(findSkillTokens(text, catalog).map((token) => [text.slice(token.start, token.end), token.entry.filePath])).toEqual([
      ['/Code-Review', review.filePath],
      ['/write-tests', tests.filePath],
    ])
  })

  it('ignores a quoted captured block command line', () => {
    expect(findSkillTokens('--- BEGIN ATTACHED SKILL: Code review ---\nCommand: /code-review\nbody', catalog)).toEqual([])
    expect(findSkillTokens('Command: /code-review', catalog)).toEqual([])
    expect(findSkillTokens('My Command: /code-review', catalog)).toHaveLength(1)
  })

  it('splits text into plain runs and pills', () => {
    expect(skillTextSegments('/code-review the parser', catalog)).toEqual([
      { text: '/code-review', entry: review },
      { text: ' the parser' },
    ])
    expect(skillTextSegments('', catalog)).toEqual([{ text: '' }])
  })

  it('sends each written skill once, in order, plus any not yet written into the draft', () => {
    expect(skillEntriesInText('/write-tests then /code-review and /write-tests', catalog)).toEqual([tests, review])
    const pending = { filePath: '/skills/other.md', title: 'Other' }
    expect(promptSkillEntries('/code-review now', catalog, [pending, review])).toEqual([review, pending])
    // Before the library list loads, a pending skill still resolves its own token.
    expect(promptSkillEntries('/other', [], [pending])).toEqual([pending])
  })

  it('keeps an inline skill on edit only while its token remains, and a chip-only skill until removed', () => {
    const attachments = [{ id: review.filePath, path: review.filePath }, { id: tests.filePath, path: tests.filePath }]
    expect(retainedSkillFiles(attachments, catalog, '/code-review this', 'review this')).toEqual([tests.filePath])
    expect(retainedSkillFiles(attachments, catalog, '/code-review this', '/code-review that')).toEqual([review.filePath, tests.filePath])
    expect(retainedSkillFiles([{ id: 'C:\\skills\\x.md' }], [{ filePath: 'C:/skills/x.md', title: 'X' }], '/x', '')).toEqual([])
  })
})

describe('pending skill identity', () => {
  it('returns the pending occurrence, not its library twin, when its token is written', () => {
    const pending = { ...review }
    const [sent] = promptSkillEntries('/code-review', catalog, [pending])
    expect(sent).toBe(pending)
  })
})

/**
 * One grammar, two implementations: this table is mirrored by the native inline-token test
 * (tests/attached_skill_discovery_tests.cpp, FindInlineTokens). Each row is [text, command, start, length]: where
 * the first token of that command sits in the text, or -1 and 0 when the text holds no token for it.
 * Offsets count UTF-16 units here and bytes in native; every row with a token is ASCII up to that token, so they agree.
 */
const BOUNDARY_VECTORS: ReadonlyArray<readonly [text: string, command: string, start: number, length: number]> = [
  ["/code-review", "code-review", 0, 12],
  ["run /code-review", "code-review", 4, 12],
  ["/code-review the parser", "code-review", 0, 12],
  ["run /Code-Review now", "code-review", 4, 12],
  ["a (/code-review b", "code-review", 3, 12],
  ["a [/code-review b", "code-review", 3, 12],
  ["a {/code-review b", "code-review", 3, 12],
  ["a \"/code-review b", "code-review", 3, 12],
  ["a '/code-review b", "code-review", 3, 12],
  ["(/code-review", "code-review", 1, 12],
  ["[/code-review", "code-review", 1, 12],
  ["{/code-review", "code-review", 1, 12],
  ["\"/code-review", "code-review", 1, 12],
  ["'/code-review", "code-review", 1, 12],
  ["/code-review.", "code-review", 0, 12],
  ["/code-review,", "code-review", 0, 12],
  ["/code-review;", "code-review", 0, 12],
  ["/code-review:", "code-review", 0, 12],
  ["/code-review!", "code-review", 0, 12],
  ["/code-review?", "code-review", 0, 12],
  ["/code-review)", "code-review", 0, 12],
  ["/code-review]", "code-review", 0, 12],
  ["/code-review}", "code-review", 0, 12],
  ["/code-review\"", "code-review", 0, 12],
  ["/code-review'", "code-review", 0, 12],
  ["a /code-review; b", "code-review", 2, 12],
  ["a /code-review: b", "code-review", 2, 12],
  ["a /code-review! b", "code-review", 2, 12],
  ["a /code-review? b", "code-review", 2, 12],
  ["a /code-review] b", "code-review", 2, 12],
  ["a /code-review} b", "code-review", 2, 12],
  ["a /code-review\" b", "code-review", 2, 12],
  ["a /code-review' b", "code-review", 2, 12],
  ["a\t/code-review\tb", "code-review", 2, 12],
  ["a\n/code-review\nb", "code-review", 2, 12],
  ["a\r\n/code-review\r\nb", "code-review", 3, 12],
  ["a\n/code-review", "code-review", 2, 12],
  ["\t/code-review\n", "code-review", 1, 12],
  ["/code-review/x", "code-review", -1, 0],
  ["a /code-review/", "code-review", -1, 0],
  ["a//code-review", "code-review", -1, 0],
  ["//code-review", "code-review", -1, 0],
  ["a/code-review", "code-review", -1, 0],
  ["src/code-review b", "code-review", -1, 0],
  ["/code-reviewer", "code-review", -1, 0],
  ["/code-review-2", "code-review", -1, 0],
  ["/code-review_x", "code-review", -1, 0],
  ["/code", "code-review", -1, 0],
  ["`/code-review`", "code-review", -1, 0],
  ["</code-review>", "code-review", -1, 0],
  ["*/code-review*", "code-review", -1, 0],
  ["=/code-review", "code-review", -1, 0],
  ["/code-review=", "code-review", -1, 0],
  ["/code-review|", "code-review", -1, 0],
  ["|/code-review", "code-review", -1, 0],
  ["\\/code-review", "code-review", -1, 0],
  ["/code-review\\", "code-review", -1, 0],
  ["caf\u00e9/code-review", "code-review", -1, 0],
  ["/code-review\u00e9", "code-review", -1, 0],
  ["/unknown now", "code-review", -1, 0],
  ["use /my_skill now", "my_skill", 4, 9],
  ["use /my_skill.", "my_skill", 4, 9],
  ["use /my_skill-2 now", "my_skill", -1, 0],
  ["/v2 now", "v2", 0, 3],
  ["(/a-b_c)", "a-b_c", 1, 6],
  ["/code-review and /code-review", "code-review", 0, 12],
  ["a/code-review then /code-review", "code-review", 19, 12],
  ["/code-review/x then (/code-review)", "code-review", 21, 12],
  ["Command: /code-review", "code-review", -1, 0],
  ["x\nCommand: /code-review", "code-review", -1, 0],
  ["My Command: /code-review", "code-review", 12, 12],
  ["Command:  /code-review", "code-review", 10, 12],
  ["Summarise this file\n\nReferenced context (quoted snapshot):\n{\"kind\":\"file\",\"text\":\"Use /code-review, then commit.\"}", "code-review", -1, 0],
  ["Referenced context (quoted snapshot):\n{\"kind\":\"file\",\"text\":\"Use /code-review, then commit.\"}", "code-review", -1, 0],
  ["run /code-review first\n\nReferenced context (quoted snapshot):\n{\"kind\":\"file\",\"text\":\"Use /code-review, then commit.\"}", "code-review", 4, 12],
  ["see\nReferenced context (quoted snapshot):\n{\"kind\":\"file\",\"text\":\"Use /code-review, then commit.\"}", "code-review", -1, 0],
  ["x Referenced context (quoted snapshot):\n{\"text\":\"/code-review\"}", "code-review", 49, 12],
  ["Referenced context: /code-review", "code-review", 20, 12],
  ["Referenced context (quoted snapshot):\n/code-review", "code-review", 38, 12],
]

describe('skill token boundaries shared with native', () => {
  it.each(BOUNDARY_VECTORS)('%j names /%s at %i (+%i)', (text, command, start, length) => {
    const [token] = findSkillTokens(text, [{ filePath: `/skills/${command}.md`, title: command, commandName: command }])
    expect(token ? [token.start, token.end - token.start] : [-1, 0]).toEqual([start, length])
  })
})

describe('quoted context appended to a send', () => {
  const quoted = (text: string, kind: 'file' | 'message' = 'file') => formatContextReferences([captureContextReference({
    kind, sourceChatId: 'chat-1', executionHostId: 'local', workspaceDirectory: '/repo', capturedAt: '2026-01-01T00:00:00.000Z',
    label: 'README.md', text, ...(kind === 'file' ? { sourcePath: 'README.md' } : { sourceMessageIndex: 0 }),
  })!])

  it('never resolves a skill from a quoted file or message snapshot', () => {
    const file = quoted('Intro\nUse /code-review, then commit.')
    const message = quoted('/code-review the parser', 'message')
    expect(file).toContain('/code-review')
    for (const context of [file, message, `${file}\n\n${message}`]) {
      expect(promptSkillEntries(`Summarise this file\n\n${context}`, catalog)).toEqual([])
      // An attachments-only send trims down to the quoted block alone.
      expect(promptSkillEntries(context, catalog)).toEqual([])
      expect(promptSkillEntries(`Then /write-tests\n\n${context}`, catalog)).toEqual([tests])
      expect(authoredText(`Then /write-tests\n\n${context}`)).toBe('Then /write-tests\n')
    }
  })

  it('draws and keeps skills by the authored text only', () => {
    const sent = `/code-review this\n\n${quoted('Then /write-tests and /code-review again')}`
    expect(skillTextSegments(sent, catalog).filter((segment) => segment.entry).map((segment) => segment.text)).toEqual(['/code-review'])
    const attachments = [{ id: review.filePath, path: review.filePath }, { id: tests.filePath, path: tests.filePath }]
    // Deleting the authored token drops the skill even though the quoted text still spells it.
    expect(retainedSkillFiles(attachments, catalog, sent, sent.replace('/code-review this', 'review this'))).toEqual([tests.filePath])
  })
})
