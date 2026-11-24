"""Send one message from the on-device composer and report the answer.

    python3 tools/cdp_turn.py [cdp-port] [text]

Uses the page's own code path (input value + send click), so it exercises
what a user does: /api/turn over loopback, the SSE stream, and rendering.
"""
import json, os, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cdp_probe import connect, evaluate

port = sys.argv[1] if len(sys.argv) > 1 else "9333"
text = sys.argv[2] if len(sys.argv) > 2 else "用一句话介绍你自己"
ws = connect(port)
js = lambda e: evaluate(ws, e)

js("(() => { const i = document.getElementById('input');"
   " i.value = %s; i.dispatchEvent(new Event('input', {bubbles:true}));"
   " document.getElementById('send').click(); return 'sent'; })()" % json.dumps(text))

for i in range(60):
    time.sleep(1)
    st = js("JSON.stringify({busy: document.getElementById('send').dataset.mode === 'stop',"
            " n: document.getElementById('thread').children.length,"
            " hint: document.getElementById('hint-status').textContent})")
    d = json.loads(st) if isinstance(st, str) else st
    if not d["busy"] and d["n"] > 0:
        break
print("loop:", st)

print(json.dumps(js("""
JSON.stringify({
  answer: (document.querySelector('.turn-bot') || {}).innerText || '',
  status: document.getElementById('hint-status').textContent,
  meta: document.getElementById('topbar-meta').textContent,
  ctx: document.getElementById('ctx-used').textContent,
  cost: document.getElementById('turn-cost').textContent,
  blocks: document.getElementById('thread').children.length
})
"""), ensure_ascii=False))
