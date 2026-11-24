"""Tool cards must survive an id that comes back.

Providers only promise that a tool-call id is unique within one step, and the
XML/CTL protocols here generate ids per turn (`call_1_1`), so the same id
returns in the next step or the next turn. The transcript used to pair events
with cards by id alone, so the second call took over the first card: the older
card lost its output (it showed the newer call's title and body) or vanished
outright, and the "open" placeholder of the new call stayed at `pending`.

  nix-shell -p python3Packages.pyte --run "python3 scripts/tui_keys/tool_cards.py"
  (or: pip install pyte; python3 scripts/tui_keys/tool_cards.py)

Exit status is the failure count.
"""
import json, os, sys, threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from harness import Term

FAILS = []


def check(name, cond, t=None):
    print(("PASS " if cond else "FAIL ") + name)
    if not cond:
        FAILS.append(name)
        if t:
            t.dump(name)


def sse(w, o):
    w.write(b"data: " + json.dumps(o).encode() + b"\n\n")
    w.flush()


CHUNK = {"id": "x", "object": "chat.completion.chunk", "model": "deepseek-flash"}


def call_chunk(i, name, args, ident=None):
    c = {"index": i, "type": "function",
         "function": {"name": name, "arguments": json.dumps(args)}}
    if ident:
        c["id"] = ident
    return {**CHUNK, "choices": [{"index": 0, "delta": {"tool_calls": [c]}}]}


def text_chunk(s):
    return {**CHUNK, "choices": [{"index": 0, "delta": {"role": "assistant",
                                                        "content": s}}]}


STOP = {**CHUNK, "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
        "usage": {"prompt_tokens": 10, "completion_tokens": 2, "total_tokens": 12}}


class Provider:
    """step(req) -> list of SSE events for that request."""

    def __init__(self, step):
        self.step = step

    def handler(self):
        step = self.step

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def do_GET(self):
                body = json.dumps({"data": [{"id": "deepseek-flash"}]}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                n = int(self.headers.get("Content-Length", 0))
                req = json.loads(self.rfile.read(n))
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                for ev in step(req):
                    sse(self.wfile, ev)
                self.wfile.write(b"data: [DONE]\n\n")
                self.wfile.flush()

        return H


def serve(step):
    srv = ThreadingHTTPServer(("127.0.0.1", 0), Provider(step).handler())
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return "http://127.0.0.1:%d/v1" % srv.server_address[1]


def calls_in_turn(msgs):
    """Tool results already returned since the last user prompt."""
    n = 0
    for m in reversed(msgs):
        if m.get("role") == "user":
            break
        if m.get("role") == "tool":
            n += 1
    return n


def cards(t, needle):
    return [l.strip() for l in t.lines() if needle in l]


def turn(t, text, settle=4.0):
    t.send(text + "\r", settle)


# --- 1. the same id twice in one turn (two steps) -------------------------
def step_same_id(req):
    done = calls_in_turn(req.get("messages", []))
    if done == 0:
        return [text_chunk("step 0\n"),
                call_chunk(0, "read_file", {"path": "first.txt"}, "call_0"), STOP]
    if done == 1:
        return [text_chunk("step 1\n"),
                call_chunk(0, "read_file", {"path": "second.txt"}, "call_0"), STOP]
    return [text_chunk("done\n"), STOP]


base = serve(step_same_id)
t = Term(cols=100, rows=44,
         args=("-b", base, "-k", "sk-test", "-m", "deepseek-flash"))
try:
    turn(t, "go")
    check("same id: the first card keeps its path", bool(cards(t, "first.txt")), t)
    check("same id: the second card has its own", bool(cards(t, "second.txt")), t)
    check("same id: two cards, not one", len(cards(t, "read_file")) == 2, t)
finally:
    t.close()


# --- 2. the same id in two turns -----------------------------------------
def step_cross_turn(req):
    msgs = req.get("messages", [])
    turn_no = sum(1 for m in msgs if m.get("role") == "user")
    if calls_in_turn(msgs) == 0 and turn_no <= 2:
        return [text_chunk("turn %d\n" % turn_no),
                call_chunk(0, "read_file", {"path": "t%d.txt" % turn_no}, "call_0"),
                STOP]
    return [text_chunk("ok\n"), STOP]


base = serve(step_cross_turn)
t = Term(cols=100, rows=44,
         args=("-b", base, "-k", "sk-test", "-m", "deepseek-flash"))
try:
    turn(t, "first question")
    check("cross turn: turn 1 card", bool(cards(t, "t1.txt")), t)
    turn(t, "second question")
    check("cross turn: turn 1 card survives", bool(cards(t, "t1.txt")), t)
    check("cross turn: turn 2 card", bool(cards(t, "t2.txt")), t)
finally:
    t.close()


# --- 3. no id at all (a gateway that never sends one) --------------------
def step_no_id(req):
    done = calls_in_turn(req.get("messages", []))
    if done == 0:
        return [text_chunk("step 0\n"),
                call_chunk(0, "read_file", {"path": "n1.txt"}), STOP]
    if done == 1:
        return [text_chunk("step 1\n"),
                call_chunk(0, "read_file", {"path": "n2.txt"}), STOP]
    return [text_chunk("done\n"), STOP]


base = serve(step_no_id)
t = Term(cols=100, rows=44,
         args=("-b", base, "-k", "sk-test", "-m", "deepseek-flash"))
try:
    turn(t, "go")
    check("no id: the first card", bool(cards(t, "n1.txt")), t)
    check("no id: the second card", bool(cards(t, "n2.txt")), t)
    check("no id: two cards", len(cards(t, "read_file")) == 2, t)
finally:
    t.close()


# --- 4. two parallel calls in one step ----------------------------------
def step_parallel(req):
    done = calls_in_turn(req.get("messages", []))
    if done == 0:
        return [text_chunk("reading both\n"),
                call_chunk(0, "read_file", {"path": "a.txt"}, "call_0"),
                call_chunk(1, "read_file", {"path": "b.txt"}, "call_1"), STOP]
    return [text_chunk("both done\n"), STOP]


base = serve(step_parallel)
t = Term(cols=100, rows=44,
         args=("-b", base, "-k", "sk-test", "-m", "deepseek-flash"))
try:
    turn(t, "go")
    check("parallel: both cards", bool(cards(t, "a.txt")) and bool(cards(t, "b.txt")), t)
finally:
    t.close()

print("FAILED:", len(FAILS))
for f in FAILS:
    print("  -", f)
sys.exit(min(len(FAILS), 100))
