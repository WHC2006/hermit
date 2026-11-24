"""Drive the on-device setup sheet through CDP: pick a provider, type the key,
press 保存, then report what the page and the engine say.

    DEEPSEEK_KEY=sk-... python3 tools/cdp_setup.py [cdp-port] [provider] [model]

The key is only ever placed in the page's input element; it is not printed.
"""
import json, os, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cdp_probe import connect, evaluate

port = sys.argv[1] if len(sys.argv) > 1 else "9333"
provider = sys.argv[2] if len(sys.argv) > 2 else "deepseek"
model = sys.argv[3] if len(sys.argv) > 3 else "deepseek-flash"
key = os.environ.get("HERMIT_TEST_KEY", "")
if not key:
    sys.exit("HERMIT_TEST_KEY is required")

ws = connect(port)


def js(expr):
    return evaluate(ws, expr)


# Open the sheet if boot did not already, then fill it. The provider sheet has
# no top-bar button of its own any more: it lives in the ⋯ menu.
js("(() => { if (!document.getElementById('layer').hidden) return 'boot';"
   " document.getElementById('more-btn').click();"
   " const b = document.querySelector('#more-menu button[data-act=provider]');"
   " if (b) b.click(); return 'menu'; })()")
time.sleep(0.6)

fill = """
(() => {
  const pick = document.getElementById('setup-provider');
  const mk = document.getElementById('setup-model');
  const ek = document.getElementById('setup-key');
  if (!pick || !mk || !ek) return 'no-sheet';
  pick.value = %s;
  pick.dispatchEvent(new Event('change', {bubbles: true}));
  mk.value = %s;
  ek.value = %s;
  return 'filled';
})()
""" % (json.dumps(provider), json.dumps(model), json.dumps(key))
print("fill:", js(fill))

print("before:", js("JSON.stringify({key_set: document.getElementById('topbar-meta').title})"))
js("document.querySelector('#sheet-actions .mx-button').click()")
time.sleep(2.5)

print("after:", json.dumps(js("""
JSON.stringify({
  layerHidden: document.getElementById('layer').hidden,
  status: document.getElementById('hint-status').textContent,
  meta: document.getElementById('topbar-meta').textContent,
  metaTitle: document.getElementById('topbar-meta').title,
  thread: document.getElementById('thread').children.length
})
"""), ensure_ascii=False))
