import { createRequire } from 'node:module'
import { pathToFileURL } from 'node:url'
import path from 'node:path'
import { readFileSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { buildState, messagesFor, shortConversation, NOW, CHAT } from './fixtures.mjs'
import { REPLIES } from './replies.mjs'
const here = path.dirname(new URL(import.meta.url).pathname)
export const { chromium } = createRequire(import.meta.url)('playwright')

// The checkout's own UI-V2, built and served, with every optional feature on so its screens show too.
export async function serve(checkout) {
  const root = path.resolve(checkout, 'UI-V2')
  for (const name of ['CUSTOM_ACP', 'WEBHOOKS', 'VCS_ADAPTERS']) process.env[`UAM_FEATURE_${name}`] = '1'
  process.chdir(root) // Tailwind and PostCSS read their config from here.
  const { build, preview } = await import(pathToFileURL(createRequire(path.join(root, 'package.json')).resolve('vite').replace(/index\.cjs$/, 'dist/node/index.js')))
  const outDir = path.join(tmpdir(), `uam-gui-capture-${process.pid}`)
  const common = { root, configFile: path.join(root, 'vite.config.ts'), logLevel: 'error' }
  // The pictures need the app's store, so the built page hands it over. Nothing in the checkout changes.
  const handOver = { name: 'hand-over-store', enforce: 'pre', transform: (code, id) => id.endsWith('/src/main.tsx') ? `import { useAppStore as pictureStore } from './store/useAppStore'\n;(window as any).__uamStore = pictureStore\n${code}` : null }
  await build({ ...common, plugins: [handOver], build: { outDir, emptyOutDir: true, minify: false, reportCompressedSize: false, sourcemap: false } })
  const server = await preview({ ...common, build: { outDir }, preview: { port: 0, host: '127.0.0.1' } })
  process.on('exit', () => rmSync(outDir, { recursive: true, force: true }))
  return { server, url: server.resolvedUrls.local[0] }
}

const catalog = (ids) => ({ checkedAt: new Date(NOW - 1800000).toISOString(), uam: { version: '5.4.0', url: 'https://example.com/release', releaseNotesExcerpt: 'Faster start and small fixes.' }, providers: ids })
const bridge = readFileSync(path.join(here, 'bridge.js'), 'utf8')

export async function openApp(browser, url, scene, size) {
  const context = await browser.newContext({ viewport: size, deviceScaleFactor: 1, reducedMotion: 'reduce', locale: 'en-US', timezoneId: 'Europe/London', permissions: [] })
  const page = await context.newPage()
  page.problems = []; page.setDefaultTimeout(5000)
  page.on('pageerror', (e) => page.problems.push('pageerror ' + e.message))
  page.on('console', (m) => { if (m.type() === 'error' && !/Blocked in pictures|Failed to load resource/.test(m.text())) page.problems.push(m.text().slice(0, 300)) })
  const state = buildState()
  if (scene.chat) state.selectedChatId = scene.chat
  scene.state?.(state)
  const providers = scene.updatesOff ? {} : { 'codex-cli': { version: '1.5.0', url: 'https://example.com/a', releaseNotesExcerpt: 'New review command.' }, 'claude-cli': { version: '2.1.0', url: 'https://example.com/b' }, 'gemini-cli': { version: '0.9.0', url: 'https://example.com/c' } }
  const storage = { 'uam-theme': 'focus', 'uam-update-catalog-v1': JSON.stringify(scene.updatesOff ? { ...catalog({}), uam: { version: '5.3.1', url: 'https://example.com/release' } } : catalog(providers)), ...(scene.storage ?? {}) }
  const fixture = { state, messages: { ...messagesFor, ...(scene.messages ?? {}) }, shortConversation, replies: { ...REPLIES, ...(scene.replies ?? {}) }, overrides: Object.keys(scene.replies ?? {}), storage, customAcp: true, subagentChat: CHAT.sub, usageEmpty: scene.usageEmpty }
  await page.clock.install({ time: NOW })
  if (!scene.browserOnly) await page.addInitScript(`window.__uamFixture = ${JSON.stringify(fixture)};\n${bridge}`)
  await page.goto(url)
  await page.waitForSelector(scene.waitFor ?? (scene.browserOnly ? '.browser-guard' : '.uam-app'), { timeout: 60000 })
  await settle(page)
  if (!scene.keepAlerts) for (let i = 0; i < 8 && await page.evaluate(() => { const buttons = document.querySelectorAll('button[aria-label="Dismiss alert"]'); buttons[0]?.click(); return buttons.length > 0 }); i++) await settle(page, 60)
  await settle(page, 200)
  return { page, context }
}
export async function settle(page, ms = 500) {
  await page.waitForTimeout(ms)
}
export async function store(page, fn, arg) {
  return page.evaluate(([source, value]) => (0, eval)(`(${source})`)(window.__uamStore, value), [fn.toString(), arg])
}
export async function setTheme(page, theme) {
  await store(page, (s, value) => { s.getState().setTheme(value) }, theme)
  await settle(page, 120)
  const shown = await page.evaluate(() => document.documentElement.dataset.theme)
  if (shown !== theme) throw new Error(`Theme is ${shown}, not ${theme}`)
}
