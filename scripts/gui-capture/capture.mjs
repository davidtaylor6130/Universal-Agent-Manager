// node capture.mjs <checkout> <output folder> [part of a scene id ...]   Takes every screen in light and dark.
import { mkdirSync, writeFileSync } from 'node:fs'
import path from 'node:path'
import { serve, chromium, openApp, setTheme } from './lib.mjs'
import { SCENES } from './scenes.mjs'
import { measure } from './measure.mjs'
const [checkout, out, ...only] = process.argv.slice(2)
const root = path.resolve(out); mkdirSync(root, { recursive: true })
const { server, url } = await serve(checkout)
const browser = await chromium.launch()
const jobs = SCENES.filter((s) => !only.length || only.some((o) => s.id.includes(o))).flatMap((s) => [{ s, size: { width: 1440, height: 900 }, tag: '' }, ...(s.narrow ? [{ s, size: { width: 1024, height: 700 }, tag: '-1024' }] : [])])
const log = [], started = Date.now()
async function one({ s, size, tag }) {
  const row = { id: s.id + tag, title: s.title, group: s.group, pictures: [] }
  let context
  try {
    const app = await openApp(browser, url, s, size); context = app.context
    const { page } = app
    await s.act?.(page)
    const themes = s.browserOnly ? ['light'] : ['light', 'focus']
    for (const theme of themes) {
      if (!s.browserOnly) await setTheme(page, theme)
      const shot = async (n) => { const file = `${s.id}${tag}${n > 1 ? `-p${n}` : ''}.${theme === 'light' ? 'light' : 'dark'}.png`; await page.screenshot({ path: path.join(root, file), animations: 'disabled' }); row.pictures.push(file) }
      await shot(1)
      if (theme === 'light') row.measure = await page.evaluate(measure)
      if (s.scroll) for (let n = 2; n < 7; n++) {
        const moved = await page.evaluate((first) => {
          const all = [...document.querySelectorAll('main *')].filter((e) => e.scrollHeight > e.clientHeight + 8 && /auto|scroll/.test(getComputedStyle(e).overflowY) && e.clientWidth > 420 && e.clientHeight > 300 && !e.closest('nav'))
          const box = all[0]; if (!box) return false
          const before = box.scrollTop; box.scrollTop = before + box.clientHeight * 0.85; return box.scrollTop > before + 4
        })
        if (!moved) break
        await page.waitForTimeout(120); await shot(n)
        if (theme === 'light') row.measure.push(...await page.evaluate(measure))
      }
      if (s.scroll) await page.evaluate(() => { for (const e of document.querySelectorAll('main *')) if (e.scrollTop && !e.closest('nav')) e.scrollTop = 0 })
    }
    row.problems = page.problems; row.unanswered = await page.evaluate(() => window.__uamUnanswered ?? {})
  } catch (error) { row.failed = String(error.message).split('\n').slice(0, 3).join(' '); try { await context?.pages()[0]?.screenshot({ path: path.join(root, `${s.id}${tag}.FAILED.png`) }) } catch {} }
  await context?.close(); log.push(row)
  if (row.failed || row.problems?.length || Object.keys(row.unanswered ?? {}).length) console.log(row.id, row.failed ?? '', (row.problems ?? []).slice(0, 2).join(' | '), JSON.stringify(row.unanswered ?? {}))
}
await Promise.all(Array.from({ length: Number(process.env.WORKERS ?? 4) }, async () => { while (jobs.length) await one(jobs.shift()) }))
const order = new Map(SCENES.map((s, i) => [s.id, i])); log.sort((a, b) => order.get(a.id.replace(/-1024$/, '')) - order.get(b.id.replace(/-1024$/, '')))
writeFileSync(path.join(root, only.length ? 'part.json' : 'pictures.json'), JSON.stringify(log))
console.log(`${log.length} screens, ${log.reduce((n, r) => n + r.pictures.length, 0)} pictures, ${log.filter((r) => r.failed).length} not reached, ${Math.round((Date.now() - started) / 1000)} s`)
await browser.close(); await server.close(); process.exit(0)
