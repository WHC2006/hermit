"""Measure the Hermit page's viewport with and without the soft keyboard.

The report the tablet gave was "the whole frame moves up when the keyboard
opens". This measures what actually moves: the layout viewport (innerHeight,
which adjustResize changes), the visual viewport (which pans), the .app
element's box, and where the composer ends up.
"""
import json
import sys
import time

sys.path.insert(0, "/home/whc/Hermit/tools")
from cdp_probe import connect, evaluate  # noqa: E402

PROBE = """(() => {
  const app = document.querySelector('.app');
  const comp = document.querySelector('.composer-wrap');
  const cs = getComputedStyle(app);
  const vv = window.visualViewport;
  return {
    innerHeight: window.innerHeight,
    innerWidth: window.innerWidth,
    visualHeight: vv ? Math.round(vv.height) : -1,
    visualTop: vv ? Math.round(vv.offsetTop) : -1,
    visualScale: vv ? +vv.scale.toFixed(3) : -1,
    appHeight: Math.round(app.getBoundingClientRect().height),
    appTop: Math.round(app.getBoundingClientRect().top),
    appPadTop: cs.paddingTop,
    appPadBottom: cs.paddingBottom,
    composerBottom: Math.round(comp.getBoundingClientRect().bottom),
    composerTop: Math.round(comp.getBoundingClientRect().top),
    scrollY: Math.round(window.scrollY),
    bodyScrollTop: Math.round(document.body.scrollTop),
    docScrollTop: Math.round(document.documentElement.scrollTop),
    active: document.activeElement ? document.activeElement.tagName : '',
  };
})()"""


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else "9333"
    action = sys.argv[2] if len(sys.argv) > 2 else "measure"
    ws = connect(port)
    if action == "measure":
        print("no-keyboard ", json.dumps(evaluate(ws, PROBE)))
        evaluate(ws, "document.getElementById('input').focus()")
        time.sleep(1.2)
        print("keyboard    ", json.dumps(evaluate(ws, PROBE)))
        evaluate(ws, "document.getElementById('input').blur()")
        time.sleep(1.0)
        print("blurred     ", json.dumps(evaluate(ws, PROBE)))
    else:
        print(json.dumps(evaluate(ws, action)))


main()
