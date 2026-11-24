"""Run many real turns through the on-device page and report every failure.

    python3 tools/cdp_soak.py [cdp-port] [rounds] [--tool]

Drives the page the way a user does: value into #input, click #send, wait for
the send button to go back to send mode. Each round records the answer length, the status hint,
the context meter and the console errors the page logged, so a round that
"works" but leaks a JS exception still shows up.

--tool asks the model to use a tool (a shell command) so the tool card, the
approval path and the transcript round-trip are exercised too, not only plain
chat.
"""
import json, os, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cdp_probe import connect, evaluate

args = [a for a in sys.argv[1:] if not a.startswith("--")]
flags = [a for a in sys.argv[1:] if a.startswith("--")]
port = args[0] if args else "9333"
rounds = int(args[1]) if len(args) > 1 else 20
use_tool = "--tool" in flags

SEEDS = [
    "用一句话介绍你自己",
    "现在几点了？只回答时间。",
    "列一下工作区里有哪些文件。",
    "写一个能打印斐波那契数列前十项的 python 函数，只给代码。",
    "1+1 等于几？",
    "工作区里有几个 .md 文件？",
    "把 'hello' 反转一下。",
    "用一句话说明什么是 JNI。",
    "说一句鼓励的话。",
    "当前是我第几轮对话？",
]
TOOL_SEEDS = [
    "运行 uname -a，把输出原样告诉我。",
    "用 shell 看看工作区的绝对路径。",
    "运行 echo hermit-soak-ok 并把输出给我。",
]

ws = connect(port)


def js(expr):
    return evaluate(ws, expr)


def snapshot():
    st = js(
        "JSON.stringify({"
        " busy: document.getElementById('send').dataset.mode === 'stop',"
        " n: document.getElementById('thread').children.length,"
        " hint: document.getElementById('hint-status').textContent,"
        " ctx: document.getElementById('ctx-used').textContent,"
        " cost: document.getElementById('turn-cost').textContent,"
        " errs: (window.__soakErrs||[]).length"
        "})"
    )
    return json.loads(st) if isinstance(st, str) else st


def last_answer():
    return js(
        "(() => { const t = document.querySelectorAll('.turn-bot');"
        " return t.length ? t[t.length-1].innerText.slice(0, 400) : ''; })()"
    )


# Collect the page's own errors next to the engine's: a silent console error
# is exactly the kind of failure a screenshot would hide.
js("""(() => {
  window.__soakErrs = [];
  window.addEventListener('error', e => window.__soakErrs.push(String(e.message)));
  window.addEventListener('unhandledrejection',
    e => window.__soakErrs.push('rejection: ' + String(e.reason && e.reason.message || e.reason)));
  return 'hooked';
})()""")

seeds = TOOL_SEEDS if use_tool else SEEDS
ok = fail = 0
report = []
for i in range(rounds):
    text = seeds[i % len(seeds)]
    errs0 = snapshot()["errs"]
    sent = js(
        "(() => { const b = document.getElementById('send');"
        " if (b.hidden) return 'send-hidden';"
        " const i = document.getElementById('input');"
        " i.value = %s; i.dispatchEvent(new Event('input', {bubbles:true}));"
        " b.click(); return 'sent'; })()" % json.dumps(text)
    )
    if sent != "sent":
        report.append({"round": i + 1, "text": text, "ok": False, "why": sent})
        fail += 1
        continue

    waited, st = 0.0, None
    while waited < 180:
        time.sleep(0.7)
        waited += 0.7
        st = snapshot()
        if not st["busy"]:
            break
    time.sleep(0.5)
    st = snapshot()
    ans = last_answer()
    errs = st["errs"] - errs0
    good = bool(ans) and errs == 0 and "错误" not in st["hint"] and "失败" not in st["hint"]
    ok += good
    fail += not good
    report.append({
        "round": i + 1, "text": text, "ok": good,
        "secs": round(waited, 1), "answer": (ans or "")[:160],
        "hint": st["hint"], "ctx": st["ctx"], "cost": st["cost"],
        "newErrs": errs,
    })
    print(json.dumps(report[-1], ensure_ascii=False), flush=True)

print()
print(json.dumps({"rounds": rounds, "ok": ok, "fail": fail,
                  "pageErrors": js("JSON.stringify(window.__soakErrs)")},
                 ensure_ascii=False))
sys.exit(0 if fail == 0 else 1)
