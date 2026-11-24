"""Audit the page's layout the way a designer would, but with numbers.

    python3 tools/cdp_audit.py [cdp-port]

Reports, for the visible screen:
  - viewport, device pixel ratio, and whether anything scrolls sideways
  - every button/chip's box in CSS px (a touch target under 44 is a bug)
  - text smaller than 12px, and any element whose text is clipped
  - the composer, top bar and side panel geometry
  - the palette actually painted (background/foreground pairs) so contrast
    can be checked against miuix tokens

Nothing is changed here; the point is evidence for the review.
"""
import json, os, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cdp_probe import connect, evaluate

port = sys.argv[1] if len(sys.argv) > 1 else "9333"
ws = connect(port)

JS = r"""
(() => {
  const px = (v) => Math.round(v * 10) / 10;
  const box = (el) => { if (!el) return null; const r = el.getBoundingClientRect();
    return {x: px(r.x), y: px(r.y), w: px(r.width), h: px(r.height)}; };
  const vis = (el) => { if (!el) return false; const r = el.getBoundingClientRect();
    return r.width > 0 && r.height > 0 && getComputedStyle(el).visibility !== 'hidden'
      && !el.hidden; };
  const cs = (el) => el ? getComputedStyle(el) : null;

  const targets = [...document.querySelectorAll('button, .chip, [role=button], textarea, input, select')]
    .filter(vis)
    .map(el => {
      const r = el.getBoundingClientRect();
      const c = getComputedStyle(el);
      return {
        id: el.id || el.className || el.tagName.toLowerCase(),
        text: (el.innerText || el.placeholder || '').trim().slice(0, 18),
        w: px(r.width), h: px(r.height),
        small: r.width < 44 || r.height < 44,
        disabled: !!el.disabled,
        radius: c.borderRadius, font: c.fontSize, color: c.color,
        bg: c.backgroundColor,
      };
    });

  const tiny = [...document.querySelectorAll('body *')].filter(el => {
    if (!vis(el)) return false;
    const t = [...el.childNodes].some(n => n.nodeType === 3 && n.textContent.trim());
    if (!t) return false;
    return parseFloat(getComputedStyle(el).fontSize) < 12;
  }).map(el => ({sel: el.id || el.className || el.tagName.toLowerCase(),
                 font: getComputedStyle(el).fontSize,
                 text: el.innerText.trim().slice(0, 22)}));

  const clipped = [...document.querySelectorAll('body *')].filter(el => {
    if (!vis(el)) return false;
    const c = getComputedStyle(el);
    const hiddenX = c.overflowX === 'hidden' || c.overflow === 'hidden';
    return hiddenX && el.scrollWidth > el.clientWidth + 1 && el.children.length === 0;
  }).map(el => ({sel: el.id || el.className || el.tagName.toLowerCase(),
                 scroll: el.scrollWidth, client: el.clientWidth,
                 text: el.innerText.trim().slice(0, 30)}));

  const root = cs(document.body);
  return JSON.stringify({
    viewport: {w: innerWidth, h: innerHeight, dpr: devicePixelRatio},
    docScroll: {w: document.documentElement.scrollWidth,
                h: document.documentElement.scrollHeight},
    sideways: document.documentElement.scrollWidth > innerWidth + 1,
    theme: document.documentElement.dataset.theme || '(none)',
    body: {bg: root.backgroundColor, color: root.color, font: root.fontFamily,
           size: root.fontSize},
    topbar: box(document.querySelector('.topbar')),
    thread: box(document.getElementById('thread')),
    composer: box(document.getElementById('composer')),
    input: box(document.getElementById('input')),
    send: box(document.getElementById('send')),
    hint: box(document.getElementById('composer-hint')),
    panel: box(document.getElementById('side') || document.querySelector('.panel')),
    targets, tiny, clipped,
  }, null, 1);
})()
"""


def js(expr):
    return evaluate(ws, expr)


out = js(JS)
print(out if isinstance(out, str) else json.dumps(out, ensure_ascii=False, indent=1))

# a couple of state-dependent things worth knowing on a tablet
print("\n-- layout variants --")
for name, expr in [
    ("sidebar", "(()=>{const s=document.getElementById('side');"
                "return s?getComputedStyle(s).display+' '+JSON.stringify(s.getBoundingClientRect().width):'none'})()"),
    ("thread children", "document.getElementById('thread').children.length"),
    ("scrollTop", "document.getElementById('thread').scrollTop + '/' + document.getElementById('thread').scrollHeight"),
]:
    print(name, "=", js(expr))
