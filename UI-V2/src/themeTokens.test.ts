import { readFileSync, readdirSync } from 'node:fs'
import { describe, expect, it } from 'vitest'

const source = (path: string) => readFileSync(new URL(path, import.meta.url), 'utf8')
const styles = source('./index.css')
const messageBlocks = source('./components/chat/MessageBlocks.tsx')
const chatView = source('./components/views/ChatView.tsx')

describe('theme token contract', () => {
  it('defines every semantic token used by chat feedback', () => {
    expect(styles).toContain('--purple:')
    expect(messageBlocks).not.toContain('var(--danger)')
    expect(chatView).not.toContain('var(--danger)')
  })

  it('lets built-in themes override the default semantic fills', () => {
    expect(styles.indexOf('/* Semantic colors')).toBeLessThan(styles.indexOf('[data-theme="midnight"]'))
  })

  it('defines the restrained Focus default with legible semantic colors and preserves custom themes', () => {
    expect(styles).toContain('[data-theme="focus"]')
    expect(styles).toMatch(/\[data-theme="focus"\]\s*\{[^}]*--accent:\s*#cf7538/s)
    expect(styles).not.toMatch(/\[data-theme="focus"\]\s*\{[^}]*#8b5cf6/s)
    expect(styles).toMatch(/\[data-theme="focus"\]\s*\{[^}]*--green:\s*#4ade80/s)
    expect(styles).toMatch(/\[data-theme="focus"\]\s*\{[^}]*--red:\s*#fb7185/s)
    expect(styles).toMatch(/\[data-theme="focus"\]\s*\{[^}]*--yellow:\s*#fbbf24/s)
    expect(source('./App.tsx')).toContain('applyDocumentTheme(theme, customThemes)')
  })

  it('keeps default text selection visibly distinct from the page surface', () => {
    const selectionRule = styles.match(/::selection\s*\{([^}]*)\}/s)?.[1] ?? ''
    const accentStrength = Number(selectionRule.match(/background:\s*color-mix\(in srgb,\s*var\(--accent\)\s+(\d+)%/)?.[1])

    expect(accentStrength).toBeGreaterThanOrEqual(50)
    expect(selectionRule).toMatch(/color:\s*var\(--text\)/)
  })

  it('keeps the hidden native input of a disabled switch invisible over the global disabled-checkbox opacity', () => {
    expect(styles).toContain('input[type="checkbox"]:disabled { opacity: .45;')
    // The switch override must outrank input[type="checkbox"]:disabled (0,2,1) regardless of source order.
    expect(styles).toMatch(/\.uam-switch input\[type="checkbox"\]:disabled \{[^}]*opacity: 0;/)
  })
})

describe('one common style', () => {
  const files = readdirSync('src', { recursive: true, encoding: 'utf8' }).map((file) => file.replaceAll('\\', '/'))
  const read = (match: RegExp) => files.filter((file) => match.test(file) && !/\.test\.|^test\//.test(file)).map((file) => [file, readFileSync(`src/${file}`, 'utf8')] as const)
  const rule = (selector: string) => styles.match(new RegExp(`(?:^|\\n)${selector.replace('.', '\\.')} \\{([^}]*)\\}`))?.[1] ?? ''
  const value = (selector: string, property: string) => rule(selector).match(new RegExp(`(?:^|[\\s;{])${property}: ([^;]+);`))?.[1]

  it('uses only the shared type and radius steps', () => {
    // The crash fallback styles itself without the app stylesheet, and the theme preview tiles draw a miniature window.
    const code = read(/\.tsx$/).filter(([file]) => !file.endsWith('InterfaceErrorBoundary.tsx'))
    for (const [file, text] of code) {
      expect(text.match(/\btext-\[\d+px\]|\brounded(?:-xl|-2xl|-3xl|-\[\d+px\])|\bfontSize: \d+|\bborderRadius: (?:[3-9]|\d{2,})\b/g), file).toBeNull()
    }
    for (const [file, css] of read(/\.css$/)) {
      const text = css.replace(/font-size: [\d.]+px; \/\* glyph size, not text \*\//g, '')
      const raw = [...text.matchAll(/([^\n{}]*)\{[^{}]*?(?:font-size: *\d+px|border-radius: *(?:[3-9]|\d{2,})px)/g)].map((match) => match[1].trim())
      expect(raw.filter((selector) => selector !== '.uam-theme-tile__surface'), file).toEqual([])
    }
  })

  it('draws small uppercase labels with one shared class', () => {
    expect(rule('.uam-label')).toMatch(/font-size: var\(--fs-xs\).*font-weight: var\(--fw-semibold\).*letter-spacing: \.08em.*text-transform: uppercase.*color: var\(--text-3\)/s)
    for (const name of ['uam-np-group', 'uam-sb-hits__label', 'uam-usage-label', 'uam-queue-row__label', 'conversation-rail-preview__label', 'qr-kicker', 'uam-set-section__title', 'uam-cmenu__section']) {
      for (const [file, text] of read(/\.tsx$/)) for (const [, before] of text.matchAll(new RegExp(`class(?:Name)?=["{'\`]+([^"'\`]*)\\b${name}(?![\\w-])`, 'g'))) expect(before, `${file} ${name}`).toContain('uam-label')
    }
  })

  it('gives every menu, picker and popover the surface of the shared menu', () => {
    const menu = readFileSync('src/components/ui/viewport-menu.css', 'utf8')
    expect(menu).toMatch(/\n\.uam-viewport-menu \{\s*border: 1px solid var\(--border-bright\);\s*border-radius: var\(--r-md\);\s*background: var\(--surface\);\s*color: var\(--text\);\s*box-shadow: var\(--elev-3\);\s*\}/)
    for (const [file, text] of read(/\.tsx$/)) {
      for (const [, props] of text.matchAll(/<ViewportMenu\b(.*?[^=]>)/gs)) {
        expect(props, file).not.toMatch(/\b(?:background|boxShadow|borderRadius|border): |\b(?:rounded|shadow)-/)
      }
    }
  })

  it('writes warning and error text in the readable text colours', () => {
    const settings = source('./components/settings/provider-settings.css')
    expect(settings).toContain(".uam-prov-status[data-tone='warning'] { color: var(--warning-text); }")
    expect(styles).toContain('.uam-menu-item--danger { color: var(--error-text); }')
    expect(source('./components/sidebar/SessionItem.tsx')).not.toContain("color: 'var(--warning)'")
  })

  it('fades message box chips that do not fit instead of cutting them', () => {
    expect(styles).toMatch(/\.uam-composer-status-chips \{[^}]*mask-image: linear-gradient/)
    expect(source('./components/layout/panels.css')).toContain('.uam-np-model[data-highlight="true"]:not([data-selected="true"])')
  })

  it('never lets focus or scrolling slide the whole window', () => {
    expect(styles).toMatch(/\.uam-app \{[^}]*overflow: clip;/)
    expect(source('./components/layout/AppShell.tsx')).not.toMatch(/overflow-hidden[^"]*uam-app/)
  })

  it('titles a failed read without a full stop', () => {
    for (const file of ['./components/layout/VcsCommitPanel.tsx', './components/settings/AutomationSettings.tsx', './components/settings/AutomationSchedules.tsx', './components/sidebar/GeminiChildBrowser.tsx', './components/chat/SecretRequestCard.tsx'])
      expect(source(file), file).not.toMatch(/title="[^"]*\."/)
  })

  it('keeps the commit panel flat like the other side panels', () => {
    const review = source('./components/shared/review.css')
    expect(review.match(/^\.uam-rv-panel \{/gm)).toHaveLength(1)
    expect(review).toContain('min-height: var(--pane-header-h);')
  })

  it('keeps a segmented choice as wide as its options', () => {
    expect(value('.uam-seg', 'width')).toBe('fit-content')
    expect(value('.uam-tabs', 'width')).toBe('fit-content')
  })

  it('keeps form fields inside the sidebar form card', () => {
    expect(styles).toContain('.uam-inline-form,\n.uam-inline-form > label { grid-template-columns: minmax(0, 1fr); }')
  })

  it('gives the tabs on top of the composer one height and a background the transcript cannot show through', () => {
    for (const name of ['.uam-composer-workspace-tab', '.uam-composer-goal-tab']) expect(value(name, 'height'), name).toBe('30px')
    // One pixel more, hidden under the composer's edge, so 30px show.
    expect(value('.uam-composer-side-controls', 'height')).toBe('31px')
    expect(value('.uam-composer-tabs__end', 'margin-bottom')).toBe('-1px')
    expect(value('.uam-composer-side-controls', 'background')).toMatch(/, var\(--surface\)\)$/)
  })

  it('draws the focus ring of the controls in those tabs inside them, where the composer cannot cover it', () => {
    const inset = '.uam-composer-side-controls :focus-visible { outline-offset: var(--focus-inset); }'
    expect(styles).toContain(inset)
    // The button rules weigh the same, so the inset only wins by coming after them.
    for (const button of ['.uam-btn:focus-visible {', '.uam-iconbtn:focus-visible {']) expect(styles.indexOf(inset), button).toBeGreaterThan(styles.lastIndexOf(button))
  })

  it('gives text fields and select triggers one height, edge and radius', () => {
    for (const property of ['height', 'padding', 'border', 'border-radius', 'font-size', 'background']) {
      expect(value('.uam-field', property), property).toBeTruthy()
      expect(value('.uam-menu-select__trigger', property), property).toBe(value('.uam-field', property))
    }
  })

  it('sets lists in messages in from the text around them', () => {
    const conversation = source('./components/chat/conversation.css')
    for (const list of ['ul', 'ol']) expect(conversation).toMatch(new RegExp(`\\.conversation-turn__body \\.prose-msg ${list} \\{[^}]*padding-left: 36px`))
  })
})
