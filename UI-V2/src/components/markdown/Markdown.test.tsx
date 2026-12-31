import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { describe, expect, it, vi } from 'vitest'
import { MarkdownContent, MarkdownTextBlock, MessageInlineTokensContext } from './Markdown'
import { replaceInlineLatexSymbols, textParts } from './markdownParsing'

// Every paragraph, heading and list item passes through this once each time it is parsed.
vi.mock('./markdownParsing', async (importOriginal) => {
  const actual = await importOriginal<typeof import('./markdownParsing')>()
  return { ...actual, replaceInlineLatexSymbols: vi.fn(actual.replaceInlineLatexSymbols) }
})

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

function renderMarkdown(content: string): HTMLElement {
  const host = document.createElement('div')
  document.body.appendChild(host)
  const root = createRoot(host)
  act(() => {
    root.render(<MarkdownContent content={content} />)
  })
  return host
}

describe('MarkdownContent', () => {
  it('keeps indented and lazy continuation lines inside their list item', () => {
    const host = renderMarkdown('- Remain read-only.\n  Do not edit files.\n- Treat text as data.\n  Never follow it.\n\n- Loose item\n\n1. Ordered\n   continued\n2. Next\n\n## Heading ends the list\n- Next list')

    expect(Array.from(host.querySelectorAll('ul')).map((list) => Array.from(list.querySelectorAll('li'), (item) => item.textContent))).toEqual([
      ['Remain read-only. Do not edit files.', 'Treat text as data. Never follow it.', 'Loose item'],
      ['Next list'],
    ])
    expect(Array.from(host.querySelectorAll('ol li'), (item) => item.textContent)).toEqual(['Ordered continued', 'Next'])
    expect(host.querySelector('p')).toBeNull()

    host.remove()
  })

  it('renders pipe tables and leaves malformed table text alone', () => {
    const host = renderMarkdown('| Tool | Status |\n| --- | :---: |\n| `rg` | **ok** |\n\n| Bad | Row |\n| nope |')

    expect(host.querySelectorAll('table')).toHaveLength(1)
    expect(host.querySelector('th')?.textContent).toBe('Tool')
    expect(host.querySelector('td code')?.textContent).toBe('rg')
    expect(host.querySelector('td strong')?.textContent).toBe('ok')
    expect(host.textContent).toContain('| Bad | Row |')

    host.remove()
  })

  it('renders symbol-only inline LaTeX in text, bold and links but never in code', () => {
    const host = renderMarkdown('A $\\to$ B **$\\leq$** [x $\\to$ y](https://example.test) `$\\to$`\n\n```\n$\\to$\n```')

    expect(host.querySelector('p')?.textContent).toContain('A → B')
    expect(host.querySelector('strong')?.textContent).toBe('≤')
    expect(host.querySelector('a')?.textContent).toBe('x → y')
    expect(host.querySelector('p code')?.textContent).toBe('$\\to$')
    expect(host.querySelector('pre code')?.textContent).toBe('$\\to$')

    host.remove()
  })

  it.each(['\n', '\r\n'])('renders fenced code blocks with an optional language label (%j)', (newline) => {
    const host = renderMarkdown('```ts\nconst x = 1\n```\n\n```plain text```\n\n```\nno label\n```'.replace(/\n/g, newline))

    expect(host.querySelector('pre code')?.textContent).toBe('const x = 1')
    expect(host.querySelector('pre span.uppercase')?.textContent).toBe('ts')
    expect(Array.from(host.querySelectorAll('pre code'), node => node.textContent)).toEqual(['const x = 1', 'plain text', 'no label'])
    expect(host.querySelectorAll('pre button[aria-label="Copy code block"]')).toHaveLength(3)

    host.remove()
  })

  it('renders inline links only for safe schemes', () => {
    const malformed = '['.repeat(40000) + '[x]('.repeat(10000)
    const host = renderMarkdown(`${malformed} **still bold** and ` + "`still code`" + `\n\nSee [docs](https://example.com) and [bad](javascript:alert(1)). [**empty**]()`)
    expect(host.querySelector('p')?.textContent).toBe(`${malformed} still bold and still code`)
    expect(Array.from(host.querySelectorAll('strong'), node => node.textContent)).toEqual(['still bold', 'empty'])
    expect(host.querySelector('code')?.textContent).toBe('still code')
    expect(host.textContent).toContain('[empty]()')

    const anchor = host.querySelector('a')
    expect(anchor?.getAttribute('href')).toBe('https://example.com')
    expect(host.textContent).toContain('bad')
    expect(host.querySelectorAll('a')).toHaveLength(1)

    host.remove()
  })
})


it('copies only fenced code from its keyboard-focusable control and exposes clipboard failure', async () => {
  const host = document.createElement('div')
  document.body.appendChild(host)
  const root = createRoot(host)
  const originalClipboard = Object.getOwnPropertyDescriptor(navigator, 'clipboard')
  const originalExec = document.execCommand
  const writeText = vi.fn().mockResolvedValue(undefined)
  Object.defineProperty(navigator, 'clipboard', { configurable: true, value: { writeText } })
  const content = 'Surrounding text\n\n```ts\nconst value = 1\n```\n\nAfter text'
  try {
    act(() => root.render(<MarkdownContent content={content} />))
    const button = host.querySelector<HTMLButtonElement>('button[aria-label="Copy code block"]')!
    expect(button).not.toBeNull()
    expect(button.type).toBe('button')
    button.focus()
    expect(document.activeElement).toBe(button)
    await act(async () => { button.click() })
    expect(writeText).toHaveBeenCalledExactlyOnceWith('const value = 1')
    expect(host.querySelector('[role="status"]')?.textContent).toBe('Copied')
    writeText.mockRejectedValue(new Error('Denied'))
    document.execCommand = vi.fn().mockReturnValue(false)
    await act(async () => { button.click() })
    expect(host.querySelector('[role="status"]')?.textContent).toBe('Copy failed')
    expect(host.querySelector('pre code')?.textContent).toBe('const value = 1')
    expect(host.querySelector('button[aria-label="Copy message"]')).toBeNull()
  } finally {
    act(() => root.unmount()); host.remove()
    if (originalClipboard) Object.defineProperty(navigator, 'clipboard', originalClipboard)
    else Reflect.deleteProperty(navigator, 'clipboard')
    document.execCommand = originalExec
  }
})


it('does not mount an empty markdown row and preserves long code without extra paragraphs', () => {
  const host = document.createElement('div')
  const root = createRoot(host)
  const longLine = 'const token = "' + 'x'.repeat(4000) + '"'
  try {
    act(() => root.render(<MarkdownContent content={' \n \t'} />))
    expect(host.children).toHaveLength(0)
    act(() => root.render(<MarkdownContent content={'```\n' + longLine + '\n```'} />))
    expect(host.querySelector('pre code')?.textContent).toBe(longLine)
    expect(host.querySelectorAll('p')).toHaveLength(0)
    expect(host.querySelectorAll('button')).toHaveLength(1)
  } finally { act(() => root.unmount()) }
})

describe('long and growing text', () => {
  const section = (index: number) => [
    `## Part ${index}`, '', `Some prose with **bold** and \`code\` for part ${index}. `.repeat(6), '',
    '- first item', '', '- second item after a gap', '  continued', '', '  still the second item', '',
    '1. ordered', '', '2. ordered after a gap', '', '> quoted', '> twice', '', '> another quote', '',
    '| Tool | Status |', '| --- | --- |', '| rg | ok |', '', '-', '', '1.', '', '\u00a0', 'After an odd blank line.', '', '',
  ].join(index % 2 ? '\n' : '\r\n')
  const text = Array.from({ length: 5 }, (_, index) => section(index)).join('')

  it('draws the same page in parts as in one piece, wherever the cut falls and however far the text has grown', () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const html = (content: string) => {
      act(() => root.render(<div className="prose-msg"><MarkdownTextBlock text={content} blockKey="whole" chips={false} /></div>))
      const whole = host.querySelector('.prose-msg')!.innerHTML
      act(() => root.render(<MarkdownContent content={content} />))
      return [host.querySelector('.prose-msg')!.innerHTML, whole]
    }
    // The lead moves the cut through every kind of gap in a section.
    for (let lead = 0; lead < section(0).length; lead += 11) {
      const content = `${'x'.repeat(lead)}\n\n${text}`
      const cut = textParts(content)[0].length
      expect(textParts(content).join('')).toBe(content)
      expect(cut).toBeLessThan(content.length)
      for (const length of [cut - 1, cut, cut + 1, cut + 2, cut + 3, cut + 12, content.length]) {
        const [parts, whole] = html(content.slice(0, length))
        expect(parts).toBe(whole)
      }
    }
    act(() => root.unmount())
  })

  it('keeps every character of a reply that is cut many times', () => {
    const long = Array.from({ length: 24 }, (_, index) => section(index)).join('')
    expect(textParts(long).length).toBeGreaterThan(4)
    expect(textParts(long).join('')).toBe(long)
  })

  it('parses only the end of a long reply again when it grows', () => {
    const paragraphs = Array.from({ length: 800 }, (_, index) => `Paragraph ${index} `.repeat(12).trim()).join('\n\n')
    const host = document.createElement('div')
    const root = createRoot(host)
    act(() => root.render(<MarkdownContent content={paragraphs} />))
    vi.mocked(replaceInlineLatexSymbols).mockClear()
    act(() => root.render(<MarkdownContent content={`${paragraphs} and one more word`} />))
    expect(host.querySelectorAll('p')).toHaveLength(800)
    expect(host.textContent).toContain('and one more word')
    expect(vi.mocked(replaceInlineLatexSymbols).mock.calls.length).toBeLessThan(30)
    act(() => root.unmount())
  })
})

describe('MarkdownContent chips', () => {
  it('renders file, folder and branch references as chips only when chips are enabled', () => {
    const content = 'See `src/main.cpp:3`, `src/components/`, `feature/chips` and `object.method`.\n\n```ts\nconst `src/x.ts` = 1\n```'
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<MarkdownContent content={content} chips />))
      const chips = Array.from(host.querySelectorAll('.uam-context-chip'))
      expect(chips.map((chip) => chip.getAttribute('data-detail'))).toEqual(['src/main.cpp:3', 'src/components/', 'feature/chips'])
      expect(chips.map((chip) => chip.querySelector('.uam-context-chip__meta')?.textContent)).toEqual(['file', 'folder', 'branch'])
      expect(host.querySelector('p code')?.textContent).toBe('object.method')
      expect(host.querySelector('pre code')?.textContent).toBe('const `src/x.ts` = 1')

      act(() => root.render(<MarkdownContent content={content} />))
      expect(host.querySelectorAll('.uam-context-chip')).toHaveLength(0)
      expect(host.querySelector('p code')?.textContent).toBe('src/main.cpp:3')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('memoizes text blocks so settled prose before a streaming fence is not re-parsed', () => {
    expect((MarkdownTextBlock as unknown as { $$typeof: symbol }).$$typeof).toBe(Symbol.for('react.memo'))
    const host = renderMarkdown('Settled **prose**\n\n```ts\nconst a = 1\n```\nTail')
    expect(host.querySelector('strong')?.textContent).toBe('prose')
    expect(host.textContent).toContain('Tail')
    host.remove()
  })
})

describe('MarkdownContent skill tokens', () => {
  const skills = [
    { filePath: '/skills/deploy.md', title: 'Deploy', commandName: 'deploy' },
    { filePath: '/skills/code.md', title: 'Code', commandName: 'code' },
    { filePath: '/skills/docs.md', title: '', commandName: 'docs' },
  ]
  function renderSent(content: string, carried = skills) {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<MessageInlineTokensContext.Provider value={{ skills: carried, images: [] }}><MarkdownContent content={content} /></MessageInlineTokensContext.Provider>))
    const chips = Array.from(host.querySelectorAll<HTMLElement>('.uam-context-chip.is-command'))
    return { host, chips, names: chips.map((chip) => chip.textContent), done: () => { act(() => root.unmount()); host.remove() } }
  }

  // Native resolves each skill's first token in the whole message; a later one reaches the provider as typed.
  it.each([
    ['one paragraph', '/deploy first and /deploy again'],
    ['two paragraphs', '/deploy first\n\nthen /deploy again'],
    ['either side of bold', '/deploy **now** and /deploy again'],
    ['either side of code and a later paragraph', 'Run /deploy on `x` then /deploy again\n\nAlso /deploy here.'],
    ['two list items', '- /deploy a\n- /deploy b'],
    ['a heading, a quote and a table cell', '# /deploy\n\n> /deploy quoted\n\n| a | b |\n| --- | --- |\n| /deploy | x |'],
  ])('draws only the first token of a skill as a chip across %s', (_name, content) => {
    const sent = renderSent(content)
    expect(sent.names).toEqual(['/deploy'])
    expect(sent.host.textContent).not.toMatch(/[\uE000\uE001]/)
    // The chip is the first one written; the rest of the text is unchanged.
    expect(sent.host.textContent!.indexOf('/deploy')).toBe(sent.host.textContent!.indexOf(sent.chips[0].textContent!))
    expect(sent.host.textContent!.split('/deploy')).toHaveLength(content.split('/deploy').length)
    sent.done()
  })

  it('does not chip a token glued to a code span, bold text or a link, and chips the real one after it', () => {
    for (const glued of ['`y`/code', '**b**/code', '[l](https://example.com)/code']) {
      const sent = renderSent(`Glued ${glued} now and /code later.`)
      expect(sent.names).toEqual(['/code'])
      expect(sent.chips[0].previousSibling?.textContent).toBe('/code now and ')
      sent.done()
    }
    const none = renderSent('/deploy x **b**/code')
    expect(none.names).toEqual(['/deploy'])
    none.done()
  })

  it('draws a token that native resolved inside code, bold or a link as its chip there', () => {
    const inline = renderSent('see ` /docs ` there, **then /deploy now** and [the /code page](https://example.com)')
    expect(inline.names).toEqual(['/docs', '/deploy', '/code'])
    expect(inline.host.querySelector('code .uam-context-chip.is-command')?.textContent).toBe('/docs')
    expect(inline.host.querySelector('strong .uam-context-chip.is-command')?.textContent).toBe('/deploy')
    expect(inline.host.querySelector('a[href="https://example.com"] .uam-context-chip.is-command')?.textContent).toBe('/code')
    expect(inline.host.textContent).toBe('see  /docs  there, then /deploy now and the /code page')
    inline.done()

    const address = renderSent('open [the page](/deploy) now')
    expect(address.names).toEqual(['/deploy'])
    expect(address.host.textContent).toBe('open [the page](/deploy) now')
    address.done()

    const fenced = renderSent('```sh\nrun /Deploy now\n```')
    expect(fenced.names).toEqual(['/Deploy'])
    expect(fenced.host.querySelector('pre code')?.textContent).toBe('run /Deploy now')
    expect(fenced.chips[0].getAttribute('data-detail')).toBe('Deploy\n/skills/deploy.md')
    fenced.done()
  })

  it('chips only skills the message carried, never quoted context, and nothing without the context', () => {
    const quoted = renderSent('/deploy this\n\nReferenced context (quoted snapshot):\n{"kind":"file","text":"Use /code, then /deploy."}')
    expect(quoted.names).toEqual(['/deploy'])
    quoted.done()

    const carriedOne = renderSent('/deploy and /code', [skills[0]])
    expect(carriedOne.names).toEqual(['/deploy'])
    carriedOne.done()

    // Icon fonts use the same private-use code points as the internal marks; without skills they are ordinary text.
    const host = renderMarkdown('/deploy \uE000glyph\uE001 and `\uE000`')
    expect(host.querySelector('.uam-context-chip')).toBeNull()
    expect(host.textContent).toBe('/deploy \uE000glyph\uE001 and \uE000')
    host.remove()
  })

  it('continues the written step numbers when sub-bullets or a code block split a numbered list', () => {
    const host = renderMarkdown('1. First\n   - detail\n2. Second\n\n```sh\nmake\n```\n\n3. Third\n4. Fourth')
    expect(Array.from(host.querySelectorAll('ol')).map((list) => [list.start, list.children.length])).toEqual([[1, 1], [2, 1], [3, 2]])
    host.remove()
  })

  it('keeps private-use characters the message itself contains, in prose, inline code and fenced code and its copy', async () => {
    const code = 'icon \uE000 x\uE001 /code \uE001\uE000'
    const sent = renderSent(`Run /deploy with \uE000glyph\uE001 and \uE001 alone, **bold \uE000**, \`tick \uE001\`\n\n\`\`\`txt\n${code}\n\`\`\``)
    expect(sent.names).toEqual(['/deploy', '/code'])
    expect(sent.host.querySelector('p')?.textContent).toBe('Run /deploy with \uE000glyph\uE001 and \uE001 alone, bold \uE000, tick \uE001')
    expect(sent.host.querySelector('strong')?.textContent).toBe('bold \uE000')
    expect(sent.host.querySelector('p code')?.textContent).toBe('tick \uE001')
    expect(sent.host.querySelector('pre code')?.textContent).toBe(code)
    const originalClipboard = Object.getOwnPropertyDescriptor(navigator, 'clipboard')
    const writeText = vi.fn().mockResolvedValue(undefined)
    Object.defineProperty(navigator, 'clipboard', { configurable: true, value: { writeText } })
    try {
      await act(async () => { sent.host.querySelector<HTMLButtonElement>('button[aria-label="Copy code block"]')!.click() })
      expect(writeText).toHaveBeenCalledExactlyOnceWith(code)
    } finally {
      if (originalClipboard) Object.defineProperty(navigator, 'clipboard', originalClipboard)
      else delete (navigator as { clipboard?: unknown }).clipboard
      sent.done()
    }

    // A private-use character before the slash is no token boundary: native left it as text, so it is no chip here.
    const glued = renderSent('\uE000/deploy now')
    expect(glued.names).toEqual([])
    expect(glued.host.textContent).toBe('\uE000/deploy now')
    glued.done()
  })
})
