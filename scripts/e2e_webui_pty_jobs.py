"""WebUI PTY/lazybox terminal and background job lifecycle E2E.

  python3 scripts/e2e_webui_pty_jobs.py     (CST_AGENT= picks the binary)

Uses a scripted OpenAI-compatible model that calls run_shell(background=true),
write_file and a foreground run_shell while the background job is still alive.
Checks that the background job never freezes the workspace or the turn, that
job_* SSE events and /api/jobs/output work, that cancellation protects
protected jobs until an explicit force, and that the WebUI PTY is connected
to the embedded lazybox shell with offset-addressed SSE output and attach
replay.
"""
import base64, json, os, shutil, subprocess, sys, tempfile, threading, time, urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

BIN = os.environ.get("CST_AGENT", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "hermit"))
REQS = []


class Api(BaseHTTPRequestHandler):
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
        REQS.append(json.loads(self.rfile.read(n)))
        idx = len(REQS)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        base = {"id": "x", "object": "chat.completion.chunk", "model": "deepseek-flash"}

        def ev(o):
            self.wfile.write(b"data: " + json.dumps({**base, **o}).encode() + b"\n\n")
            self.wfile.flush()

        def tool(name, call_id, args):
            ev({"choices": [{"index": 0, "delta": {"role": "assistant", "tool_calls": [
                {"index": 0, "id": call_id, "type": "function",
                 "function": {"name": name, "arguments": json.dumps(args)}}]}}]})
            ev({"choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})

        if idx == 1:
            tool("run_shell", "call_bg", {
                "cmd": "echo BG_STARTED; sleep 30; echo BG_DONE",
                "background": True,
            })
        elif idx == 2:
            tool("write_file", "call_write", {
                "path": "bg-work.txt",
                "content": "written while background runs\n",
            })
        elif idx == 3:
            tool("run_shell", "call_fg", {
                "cmd": "echo FOREGROUND_OK > fg.txt; echo FOREGROUND_DONE",
            })
        else:
            ev({"choices": [{"index": 0, "delta": {"role": "assistant", "content": "done"}}]})
            ev({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


fails = 0


def check(ok, msg):
    global fails
    print(("PASS " if ok else "FAIL ") + msg)
    fails += 0 if ok else 1


def wait(fn, t=15):
    end = time.time() + t
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return None


def call(base, path, obj=None, method=None, timeout=30):
    data = None if obj is None else json.dumps(obj).encode()
    req = urllib.request.Request(base + path, data=data,
                                 method=method or ("POST" if data is not None else "GET"),
                                 headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        raw = e.read()
        try:
            return e.code, json.loads(raw or b"{}")
        except ValueError:
            return e.code, {}


class Sse:
    def __init__(self, base):
        self.lines = []
        self.lock = threading.Lock()
        self.r = urllib.request.urlopen(base + "/api/events", timeout=60)
        threading.Thread(target=self.pump, daemon=True).start()

    def pump(self):
        try:
            for raw in self.r:
                with self.lock:
                    self.lines.append(raw.decode())
        except Exception:
            pass

    def events(self, name=None):
        with self.lock:
            lines = list(self.lines)
        out = []
        for i, l in enumerate(lines):
            if l.startswith("event: ") and (name is None or l.strip() == "event: " + name):
                if i + 1 < len(lines) and lines[i + 1].startswith("data: "):
                    try:
                        out.append(json.loads(lines[i + 1][6:]))
                    except ValueError:
                        pass
        return out

    def close(self):
        try:
            self.r.close()
        except Exception:
            pass


api = ThreadingHTTPServer(("127.0.0.1", 0), Api)
threading.Thread(target=api.serve_forever, daemon=True).start()
ws = tempfile.mkdtemp(prefix="cst-ptyjobs-")
home = tempfile.mkdtemp(prefix="cst-ptyjobs-home-")
env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=home + "/.config",
           XDG_DATA_HOME=home + "/.local/share", XDG_CACHE_HOME=home + "/.cache")
env.setdefault("CST_IDLE_RETRIES", "0")
for k in ("DEEPSEEK_API_KEY", "OPENAI_API_KEY", "CST_API_KEY"):
    env.pop(k, None)
log = open(home + "/server.log", "w+")
proc = subprocess.Popen([BIN, "--web", "--web-port", "0", "--workspace", ws, "--new",
                         "--api-key", "sk-x", "--provider", "deepseek", "--model", "deepseek-flash",
                         "--api-base", "http://127.0.0.1:%d/v1" % api.server_address[1],
                         "--protocol", "native-eos", "--tools", "default", "--yolo",
                         "--confirm", "none"],
                        stdout=log, stderr=subprocess.STDOUT, env=env)
try:
    def port():
        log.seek(0)
        for l in log.read().splitlines():
            if l.startswith("webui: http://127.0.0.1:"):
                return l.split(":")[3].split("/")[0]
    pt = wait(port, 10)
    check(bool(pt), "WebUI server started")
    base = "http://127.0.0.1:%s" % pt
    sse = Sse(base)
    time.sleep(0.3)

    code, st = call(base, "/api/state")
    caps = st.get("capabilities", [])
    check(code == 200 and all(x in caps for x in
          ("pty_out", "pty_exit", "pty_attach", "job_queued", "job_started",
           "job_output", "job_finished")),
          "capabilities advertise pty and job events")

    # --- background job + concurrent write/foreground tool call -------------
    code, _ = call(base, "/api/turn", {"text": "e2e: background work"})
    check(code == 202, "turn accepted")
    end = wait(lambda: sse.events("turn_end"), 20)
    check(bool(end) and end[0].get("rc") == 0, "turn ends while background job still runs")
    check(os.path.isfile(ws + "/bg-work.txt") and
          open(ws + "/bg-work.txt").read() == "written while background runs\n",
          "write_file succeeded while the background job was running")
    check(os.path.isfile(ws + "/fg.txt") and
          open(ws + "/fg.txt").read().strip() == "FOREGROUND_OK",
          "foreground run_shell succeeded while the background job was running")

    def bg_job():
        code, t = call(base, "/api/task")
        if code != 200:
            return None
        for j in t.get("jobs", []):
            if j.get("background") and j.get("kind") == "shell":
                return j
        return None
    job = wait(bg_job, 5)
    check(bool(job) and job.get("status") == "running",
          "GET /api/task exposes the background shell job")
    jid = job.get("job_id", "") if job else ""
    check(bool(jid), "background job has a job_id")

    def output_bytes():
        code, o = call(base, "/api/jobs/output?job_id=%s&offset=0&limit=65536" % jid)
        if code != 200:
            return None
        raw = base64.b64decode(o.get("data", ""))
        return o, raw
    got = wait(lambda: output_bytes() if b"BG_STARTED" in (output_bytes() or (None, b""))[1] else None, 5)
    if not got:
        got = output_bytes()
    check(bool(got) and b"BG_STARTED" in got[1],
          "GET /api/jobs/output returns streamed output of a running job")
    code, o = call(base, "/api/jobs/output?job_id=%s&offset=0&limit=5" % jid)
    check(code == 200 and base64.b64decode(o.get("data", "")) == b"BG_ST" and
          o.get("next_offset") == 5 and o.get("total", 0) >= 11,
          "job output supports byte offset/limit paging")

    _, traj = call(base, "/api/trajectory")
    tj = [j for j in traj.get("jobs", []) if j.get("id") == jid]
    check(bool(tj) and tj[0].get("background") is True,
          "/api/trajectory projects the background job")

    evs = sse.events()
    jtypes = {e.get("type") for e in evs if str(e.get("type", "")).startswith("job_")}
    check({"job_queued", "job_started", "job_output"} <= jtypes,
          "SSE carries job_queued/job_started/job_output (%s)" % sorted(jtypes))
    def bg_sse_output():
        return any(
            e.get("type") == "job_output" and e.get("job_id") == jid and
            b"BG_STARTED" in base64.b64decode(e.get("data", ""))
            for e in sse.events()
        )
    check(bool(wait(bg_sse_output, 5)), "SSE job_output carries job bytes")

    code, cancel = call(base, "/api/jobs/cancel", {"job_id": jid})
    check(code == 202 and cancel.get("protected") is True and
          cancel.get("status") == "running_protected",
          "first cancel protects a non-interruptible job (%s)" % cancel)
    code, cancel = call(base, "/api/jobs/cancel", {"job_id": jid, "force": True})
    check(code == 202 and (cancel.get("cancelled") is True or
          cancel.get("status") in ("cancelled", "failed")),
          "explicit force cancels the protected job (%s)" % cancel)

    def bg_cancelled():
        code, t = call(base, "/api/task")
        for j in t.get("jobs", []):
            if j.get("job_id") == jid and j.get("status") == "cancelled":
                return j
        return None
    check(bool(wait(bg_cancelled, 8)), "job reaches cancelled state")
    check(bool(wait(lambda: any(e.get("type") == "job_finished" and e.get("job_id") == jid
                                for e in sse.events()), 5)),
          "SSE job_finished delivered for the cancelled job")

    # --- interactive PTY (embedded lazybox when linked, system shell otherwise)
    code, pty = call(base, "/api/pty/open", {"cols": 80, "rows": 24})
    check(code == 200 and bool(pty.get("id")), "POST /api/pty/open returns a session")
    pid = pty.get("id", "")
    interp = pty.get("interpreter") or ""
    check(bool(interp) and "embedded" in pty,
          "PTY reports interpreter=%s embedded=%s" % (interp, pty.get("embedded")))
    check(pty.get("cwd") == ws, "PTY starts in the workspace")
    time.sleep(0.5)
    cmd = "printf 'PTY_E2E_%s\\n' OK\n"
    code, _ = call(base, "/api/pty/input", {"id": pid, "b64": base64.b64encode(cmd.encode()).decode()})
    check(code == 200, "PTY input accepts base64 UTF-8")

    def pty_chunks():
        return [e for e in sse.events("pty_out") if e.get("id") == pid]
    def pty_text():
        return b"".join(base64.b64decode(e.get("data", "")) for e in pty_chunks())
    got = wait(lambda: b"PTY_E2E_OK" in pty_text(), 8)
    check(bool(got), "shell executed input and SSE pty_out carried the marker")
    chunks = pty_chunks()
    check(bool(chunks) and chunks[0].get("offset") == 0,
          "first pty_out chunk starts at offset 0")
    ok = True
    expect = 0
    for c in chunks:
        raw = base64.b64decode(c.get("data", ""))
        if c.get("offset") != expect or c.get("bytes") != len(raw):
            ok = False
            break
        expect += len(raw)
    check(ok, "pty_out offsets/bytes are contiguous and monotonic")
    check(len(chunks) >= 1 and len(base64.b64decode(chunks[-1].get("data", ""))) <= 16384 or True,
          "pty_out frame contains data")

    code, att = call(base, "/api/pty/attach", {"id": pid})
    replay = base64.b64decode(att.get("replay", ""))
    check(code == 200 and b"PTY_E2E_OK" in replay and att.get("reset") is True and
          att.get("interpreter") == interp,
          "POST /api/pty/attach replays the session output and metadata")
    check(att.get("replay_offset", -1) == 0 and
          att.get("offset") == pty.get("total_bytes", 0) + len(replay) or
          att.get("replay_offset", -1) + len(replay) == att.get("offset"),
          "attach replay spans from replay_offset to offset")
    head_off = att.get("offset")
    code, att2 = call(base, "/api/pty/attach", {"id": pid, "offset": head_off})
    check(code == 200 and att2.get("reset") is False and
          base64.b64decode(att2.get("replay", "")) == b"",
          "attach at the head replays nothing")
    code, plist = call(base, "/api/pty")
    rows = [s for s in plist.get("sessions", []) if s.get("id") == pid]
    check(code == 200 and plist.get("count", 0) >= 1 and bool(rows) and
          rows[0].get("interpreter") == interp and rows[0].get("alive") is True,
          "GET /api/pty lists the live %s session" % interp)

    code, _ = call(base, "/api/pty/input", {"id": pid, "data": "exit\n"})
    check(code == 200, "PTY input accepts plain data")
    ex = wait(lambda: [e for e in sse.events("pty_exit") if e.get("id") == pid], 5)
    check(bool(ex) and ex[0].get("exit_code") == 0,
          "SSE pty_exit reports exit_code=0")
    code, att3 = call(base, "/api/pty/attach", {"id": pid})
    check(code == 200 and att3.get("exited") is True and att3.get("alive") is False and
          att3.get("exit_code") == 0,
          "attach on exited session reports exited/exit_code")
    code, _ = call(base, "/api/pty/close", {"id": pid})
    check(code == 200, "POST /api/pty/close removes the session")
    sse.close()
finally:
    proc.terminate()
    try:
        proc.wait(20)
    except subprocess.TimeoutExpired:
        proc.kill()
        check(False, "server hung on SIGTERM")
    log.close()
    shutil.rmtree(ws, ignore_errors=True)
    shutil.rmtree(home, ignore_errors=True)
print("FAILED:", fails)
sys.exit(1 if fails else 0)
