import { FileInspectionContext, KnownBranchesContext } from '../shared/fileInspectionContext'
import { inlineFileReference, parseFileReference, type FileReference } from '../../utils/fileReferences'
import { createContext, memo, ReactNode, useContext } from 'react'
import { skillCommandName, skillTextSegments, type SkillTokenEntry } from '../../utils/skillTokens'
import { imageMarker, placedImages } from '../../utils/imageTokens'
import type { Attachment } from '../../types/message'
import { CopyTextButton } from '../chat/StatusHelpers'
import { ContextChip } from '../chat/ContextChip'
import { Tooltip } from '../ui'
import { inlineChipFor, isPotentialTableRow, parseTableSeparator, replaceInlineLatexSymbols, safeHref, splitTableRow, textParts } from './markdownParsing'

/** What a sent message wrote inline: skills as `/command`, images as `[Image: name]`. Both render as chips; null elsewhere. */
export type MessageInlineTokens = { skills: readonly SkillTokenEntry[]; images: readonly Attachment[] }
export const MessageInlineTokensContext = createContext<MessageInlineTokens | null>(null)

// Private-use marks around each resolved token. Tokens are decided once over the whole message (first token per skill,
// one marker per image, real text boundaries, authored text only: what the composer drew and native replaced), then the
// marks ride through whatever slices the Markdown below cuts, so a slice edge never invents or repeats a chip. An image
// is marked as `#` and its place in the list, which tells two images of one name apart. A mark character the message
// itself contains is escaped with an opening mark before it, so every character written is shown and copied.
const MARK_OPEN = '\uE000'
const MARK_CLOSE = '\uE001'
const MARKS = /[\uE000\uE001]/g
// What follows an opening mark: one escaped mark character, or a token up to its closing mark.
const MARKED = /\uE000([\uE000\uE001]|[^\uE000\uE001]+\uE001)/g
const markedImage = (name: string, images: readonly Attachment[]) => name.startsWith('#') ? images[Number(name.slice(1))] : undefined
const unmarked = (text: string, { images }: MessageInlineTokens) => text.replace(MARKED, (_match, marked: string) => {
  if (marked.length === 1) return marked
  const name = marked.slice(0, -1)
  const image = markedImage(name, images)
  return image ? imageMarker(image.name) : name
})

function markTokens(content: string, { skills, images }: MessageInlineTokens): string {
  const written = (text: string) => text.replace(MARKS, `${MARK_OPEN}$&`)
  // A marker holds no `/`, so it always lies whole inside one plain segment.
  const places = placedImages(content, images)
  let offset = 0
  let result = ''
  for (const segment of skillTextSegments(content, skills)) {
    const start = offset
    offset += segment.text.length
    if (segment.entry) { result += `${MARK_OPEN}${segment.text}${MARK_CLOSE}`; continue }
    let cursor = start
    for (const place of places) {
      if (place.start < start || place.end > offset) continue
      result += `${written(content.slice(cursor, place.start))}${MARK_OPEN}#${images.findIndex((image) => image.id === place.id)}${MARK_CLOSE}`
      cursor = place.end
    }
    result += written(content.slice(cursor, offset))
  }
  return result
}

/** Text with any marked tokens drawn as chips; `literal` leaves the rest exactly as written (code). */
function plainText(text: string, keyPrefix: string, tokens: MessageInlineTokens | null, literal = false): ReactNode {
  const prose = literal ? (part: string) => part : replaceInlineLatexSymbols
  // Without tokens nothing was marked, and these code points are ordinary characters (icon fonts use them).
  if (!tokens || !text.includes(MARK_OPEN)) return prose(text)
  return text.split(MARKED).map((part, index) => {
    if (index % 2 === 0) return prose(part)
    // An escaped mark character of the message's own.
    if (part.length === 1) return part
    const name = part.slice(0, -1)
    const image = markedImage(name, tokens.images)
    if (image) return <ContextChip key={`${keyPrefix}-image-${index}`} kind="image" inline name={image.name} detail={image.path || image.name}
      path={!image.source || image.source === 'legacy_path' ? image.path : undefined} />
    const entry = tokens.skills.find((candidate) => skillCommandName(candidate) === name.slice(1).toLowerCase())
    return <ContextChip key={`${keyPrefix}-skill-${index}`} kind="skill" inline name={name} detail={entry ? `${entry.title ? `${entry.title}\n` : ''}${entry.filePath}` : name} />
  })
}

/** chipBranches is null when inline code should stay plain (chips disabled for this surface). */
function renderInlineMarkdown(text: string, keyPrefix: string, inspect: ((reference: FileReference) => void) | null, chipBranches: readonly string[] | null, tokens: MessageInlineTokens | null = null): ReactNode[] {
  const nodes: ReactNode[] = []
  let pattern = /(`[^`]+`|\*\*[^*]+?\*\*|\[[^\[\]]+\]\()/g
  let lastIndex = 0
  let match: RegExpExecArray | null

  while ((match = pattern.exec(text)) !== null) {
    let token = match[0]
    if (token.startsWith('[')) {
      const end = text.indexOf(')', pattern.lastIndex)
      if (end < 0) {
        // No later link can close; keep parsing code and bold without rescanning the suffix.
        pattern = /(`[^`]+`|\*\*[^*]+?\*\*)/g
        pattern.lastIndex = match.index
        continue
      }
      if (end === pattern.lastIndex) {
        pattern.lastIndex = match.index + 1
        continue
      }
      token = text.slice(match.index, end + 1)
      pattern.lastIndex = end + 1
    }
    if (match.index > lastIndex) {
      nodes.push(plainText(text.slice(lastIndex, match.index), `${keyPrefix}-${lastIndex}`, tokens))
    }

    const key = `${keyPrefix}-${match.index}`
    if (tokens && token.includes(MARK_OPEN)) {
      // A token counts even inside code, bold or a link, so it draws as its chip there too.
      // A token in a link's address has nowhere to show, so that link stays as written with the chip in it.
      const link = token.startsWith('[') ? token.match(/^\[([^\[\]]+)\]\(([^)]+)\)$/) : null
      const href = link && !link[2].includes(MARK_OPEN) ? safeHref(link[2]) : undefined
      nodes.push(token.startsWith('`') ? <code key={key}>{plainText(token.slice(1, -1), key, tokens, true)}</code>
        : token.startsWith('**') ? <strong key={key}>{plainText(token.slice(2, -2), key, tokens)}</strong>
        : link && href ? <a key={key} href={href} target="_blank" rel="noreferrer">{plainText(link[1], key, tokens)}</a>
        : <span key={key}>{plainText(token, key, tokens)}</span>)
    } else if (token.startsWith('`')) {
      const value = token.slice(1, -1)
      const chip = chipBranches ? inlineChipFor(value, chipBranches) : null
      const reference = inspect ? inlineFileReference(value) : null
      if (chip) {
        nodes.push(<ContextChip key={key} kind={chip.kind} name={chip.name} detail={value} path={chip.reference?.path} reference={chip.reference} />)
        lastIndex = match.index + token.length
        continue
      }
      // ui: raw button kept — Button asLink is inline-flex with pill height and padding, which breaks text flow inside code
      nodes.push(<code key={key}>{reference ? <Tooltip label="Inspect file"><button type="button" style={{ color: 'var(--accent)', background: 'transparent', border: 'none', padding: 0, font: 'inherit', cursor: 'pointer' }} onClick={() => inspect?.(reference)}>{value}</button></Tooltip> : value}</code>)
    } else if (token.startsWith('**')) {
      nodes.push(<strong key={key}>{replaceInlineLatexSymbols(token.slice(2, -2))}</strong>)
    } else {
      const link = token.match(/^\[([^\[\]]+)\]\(([^)]+)\)$/)
      const href = link ? safeHref(link[2]) : undefined
      const file = !href && inspect && link ? parseFileReference(link[2]) : null
      nodes.push(
        href ? (
          <a key={key} href={href} target="_blank" rel="noreferrer">
            {replaceInlineLatexSymbols(link?.[1] ?? '')}
          </a>
        ) : file ? (
          // ui: raw button kept — Button asLink is inline-flex with pill height and padding, which breaks text flow inside prose
          <Tooltip key={key} label="Inspect file"><button type="button" style={{ color: 'var(--accent)', background: 'transparent', border: 'none', padding: 0, font: 'inherit', cursor: 'pointer' }} onClick={() => inspect?.(file)}>{replaceInlineLatexSymbols(link?.[1] ?? '')}</button></Tooltip>
        ) : (
          <span key={key}>{link ? replaceInlineLatexSymbols(link[1]) : token}</span>
        )
      )
    }

    lastIndex = match.index + token.length
  }

  if (lastIndex < text.length) {
    nodes.push(plainText(text.slice(lastIndex), `${keyPrefix}-${lastIndex}`, tokens))
  }

  return nodes
}

const BULLET_ITEM = /^[-*]\s+/
const ORDERED_ITEM = /^\d+[.)]\s+/
/** Lines that open another block, so they end a list item rather than continue it. */
const BLOCK_START = /^(#{1,3}\s|>|[-*]\s|\d+[.)]\s)/

/** A list item runs on through indented or lazy lines, as in Markdown; a blank line only ends the list when no item or indented line follows. */
function readListItems(lines: string[], start: number, marker: RegExp): { items: string[]; next: number } {
  const items: string[] = []
  let index = start
  while (index < lines.length) {
    const trimmed = lines[index].trim()
    if (marker.test(trimmed)) {
      items.push(trimmed.replace(marker, ''))
      index++
    } else if (!trimmed) {
      let following = index + 1
      while (following < lines.length && !lines[following].trim()) following++
      if (following >= lines.length) break
      const next = lines[following]
      if (!marker.test(next.trim()) && !(/^\s/.test(next) && !BLOCK_START.test(next.trim()))) break
      index = following
    } else if (BLOCK_START.test(trimmed) || isPotentialTableRow(trimmed)) {
      break
    } else {
      items[items.length - 1] += ` ${trimmed}`
      index++
    }
  }
  return { items, next: index }
}

// Settled text before a streaming code fence, and settled parts of long text, keep their props, so memo skips re-parsing them.
export const MarkdownTextBlock = memo(function MarkdownTextBlock({ text, blockKey, chips }: { text: string; blockKey: string; chips: boolean }) {
  const inspect = useContext(FileInspectionContext)
  const knownBranches = useContext(KnownBranchesContext)
  const chipBranches = chips ? knownBranches : null
  const tokens = useContext(MessageInlineTokensContext)
  const lines = text.replace(/\r\n/g, '\n').split('\n')
  const nodes: ReactNode[] = []
  let paragraph: string[] = []
  let index = 0

  const flushParagraph = () => {
    if (paragraph.length === 0) return
    const content = paragraph.join(' ')
    nodes.push(<p key={`${blockKey}-p-${nodes.length}`}>{renderInlineMarkdown(content, `${blockKey}-p-${nodes.length}`, inspect, chipBranches, tokens)}</p>)
    paragraph = []
  }

  while (index < lines.length) {
    const line = lines[index]
    const trimmed = line.trim()

    if (!trimmed) {
      flushParagraph()
      index++
      continue
    }

    if (index + 1 < lines.length && isPotentialTableRow(trimmed)) {
      const headerCells = splitTableRow(trimmed)
      const alignments = parseTableSeparator(lines[index + 1].trim(), headerCells.length)
      if (alignments) {
        flushParagraph()
        index += 2
        const bodyRows: string[][] = []
        while (index < lines.length && isPotentialTableRow(lines[index].trim())) {
          const rowCells = splitTableRow(lines[index].trim())
          if (rowCells.length !== headerCells.length) break
          bodyRows.push(rowCells)
          index++
        }

        nodes.push(
          <div key={`${blockKey}-table-${index}`} className="prose-msg-table-scroll">
            <table>
              <thead>
                <tr>
                  {headerCells.map((cell, cellIndex) => (
                    <th key={`${blockKey}-th-${index}-${cellIndex}`} style={{ textAlign: alignments[cellIndex] }}>
                      {renderInlineMarkdown(cell, `${blockKey}-th-${index}-${cellIndex}`, inspect, chipBranches, tokens)}
                    </th>
                  ))}
                </tr>
              </thead>
              <tbody>
                {bodyRows.map((row, rowIndex) => (
                  <tr key={`${blockKey}-tr-${index}-${rowIndex}`}>
                    {row.map((cell, cellIndex) => (
                      <td
                        key={`${blockKey}-td-${index}-${rowIndex}-${cellIndex}`}
                        style={{ textAlign: alignments[cellIndex] }}
                      >
                        {renderInlineMarkdown(cell, `${blockKey}-td-${index}-${rowIndex}-${cellIndex}`, inspect, chipBranches, tokens)}
                      </td>
                    ))}
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        )
        continue
      }
    }

    const heading = trimmed.match(/^(#{1,3})\s+(.+)$/)
    if (heading) {
      flushParagraph()
      const level = heading[1].length
      const content = renderInlineMarkdown(heading[2], `${blockKey}-h-${index}`, inspect, chipBranches, tokens)
      if (level === 1) nodes.push(<h1 key={`${blockKey}-h-${index}`}>{content}</h1>)
      else if (level === 2) nodes.push(<h2 key={`${blockKey}-h-${index}`}>{content}</h2>)
      else nodes.push(<h3 key={`${blockKey}-h-${index}`}>{content}</h3>)
      index++
      continue
    }

    if (BULLET_ITEM.test(trimmed) || ORDERED_ITEM.test(trimmed)) {
      flushParagraph()
      const ordered = !BULLET_ITEM.test(trimmed)
      // Sub-bullets and code blocks split a list, so each part keeps the number its first step was written with.
      const start = ordered ? parseInt(trimmed, 10) : undefined
      const list = readListItems(lines, index, ordered ? ORDERED_ITEM : BULLET_ITEM)
      const key = `${blockKey}-${ordered ? 'ol' : 'ul'}-${index}`
      index = list.next
      const items = list.items.map((item, itemIndex) => <li key={`${key}-${itemIndex}`}>{renderInlineMarkdown(item, `${key}-${itemIndex}`, inspect, chipBranches, tokens)}</li>)
      nodes.push(ordered ? <ol key={key} start={start}>{items}</ol> : <ul key={key}>{items}</ul>)
      continue
    }

    if (/^>\s?/.test(trimmed)) {
      flushParagraph()
      const quoteLines: string[] = []
      while (index < lines.length && /^>\s?/.test(lines[index].trim())) {
        quoteLines.push(lines[index].trim().replace(/^>\s?/, ''))
        index++
      }
      nodes.push(
        <blockquote key={`${blockKey}-quote-${index}`}>
          {renderInlineMarkdown(quoteLines.join(' '), `${blockKey}-quote-${index}`, inspect, chipBranches, tokens)}
        </blockquote>
      )
      continue
    }

    paragraph.push(trimmed)
    index++
  }

  flushParagraph()
  return <>{nodes}</>
})

export const MarkdownContent = memo(function MarkdownContent({ content: source, chips = false }: { content: string; chips?: boolean }) {
  const tokens = useContext(MessageInlineTokensContext)
  if (!source.trim()) return null
  const content = tokens ? markTokens(source, tokens) : source
  const parts: ReactNode[] = []
  const fencePattern = /```(?:([A-Za-z0-9_-]+)\r?\n|\r?\n)?([\s\S]*?)```/g
  let lastIndex = 0
  let match: RegExpExecArray | null
  const pushText = (start: number, end: number) => {
    let at = start
    for (const text of textParts(content.slice(start, end))) {
      parts.push(<MarkdownTextBlock key={`text-${at}`} blockKey={`text-${at}`} text={text} chips={chips} />)
      at += text.length
    }
  }

  while ((match = fencePattern.exec(content)) !== null) {
    if (match.index > lastIndex) pushText(lastIndex, match.index)

    const language = match[1]?.trim()
    const code = match[2].replace(/\r?\n$/, '')
    parts.push(
      <pre key={`code-${match.index}`}>
        <div className="mb-2 flex items-center justify-between gap-2 text-xs" style={{ color: 'var(--text-3)' }}>
          <span className="uppercase">{language}</span>
          <CopyTextButton text={tokens ? unmarked(code, tokens) : code} label="Copy code block" title="Copy code block" />
        </div>
        <code>{plainText(code, `code-${match.index}`, tokens, true)}</code>
      </pre>
    )
    lastIndex = match.index + match[0].length
  }

  if (lastIndex < content.length) pushText(lastIndex, content.length)

  return <div className="prose-msg">{parts}</div>
})
