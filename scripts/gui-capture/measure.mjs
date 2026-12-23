// Runs in the page: the look of every visible text, control and box, for comparing screens by numbers.
export function measure() {
  const rows = [], seen = new Set()
  const skip = (e) => e.closest('.xterm, .cm-editor, .uam-prose pre, [aria-hidden="true"], .sr-only')
  for (const e of document.querySelectorAll('body *')) {
    if (skip(e)) continue
    const r = e.getBoundingClientRect(); if (r.width < 2 || r.height < 2 || r.bottom < 0 || r.top > innerHeight || r.right < 0 || r.left > innerWidth) continue
    const c = getComputedStyle(e); if (c.visibility === 'hidden' || Number(c.opacity) === 0) continue
    const text = [...e.childNodes].filter((n) => n.nodeType === 3).map((n) => n.textContent.trim()).join(' ').trim()
    const role = e.getAttribute('role') || e.tagName.toLowerCase(), control = /^(button|input|select|textarea|combobox|switch|tab|menuitem|option|a)$/.test(role) || /^(BUTTON|INPUT|SELECT|TEXTAREA)$/.test(e.tagName)
    const boxed = control || (parseFloat(c.borderTopWidth) > 0 && parseFloat(c.borderBottomWidth) > 0) || (c.borderRadius !== '0px' && c.backgroundColor !== 'rgba(0, 0, 0, 0)')
    if (!text && !boxed && e.tagName !== 'svg') continue
    if (e.tagName !== 'svg' && e.closest('svg')) continue
    const cut = text && e.scrollWidth > e.clientWidth + 1 && c.overflow === 'visible' && c.display !== 'inline'
    const row = { tag: e.tagName.toLowerCase(), role, cls: String(e.className?.baseVal ?? e.className).slice(0, 120), text: text.slice(0, 50), w: Math.round(r.width), h: Math.round(r.height * 10) / 10, fs: c.fontSize, fw: c.fontWeight, ls: c.letterSpacing, tt: c.textTransform, col: c.color, bg: c.backgroundColor, br: c.borderRadius, bw: c.borderTopWidth, bc: c.borderTopColor, pad: c.padding, sh: c.boxShadow === 'none' ? '' : c.boxShadow.slice(0, 60), ff: c.fontFamily.split(',')[0], cut: cut || undefined, out: r.right > innerWidth + 1 || undefined }
    const key = JSON.stringify({ ...row, text: '', w: 0 }); if (seen.has(key)) continue; seen.add(key); rows.push(row)
  }
  return rows
}
