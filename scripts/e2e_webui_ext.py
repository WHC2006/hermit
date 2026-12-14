"""WebUI /init, /skill, extensions and the thinking switch against a fake API.

  python3 scripts/e2e_webui_ext.py      (CST_AGENT= picks the binary)

Checks: show_thinking is validated, lands in the state and in settings.json;
/api/skill inlines the skill and 404s an unknown one; /api/init sends the
AGENTS.md prompt; /api/extensions lists skills and the built-in roles;
trust and reload work and write settings.json; the changing calls are a 409
while a turn runs, the listing is not; /api/workers/config validates and
stores the role routing, and /api/worktree refuses a foreign worktree.
HOME points at a temp dir.
"""
import json, os, shutil, subprocess, sys, tempfile, threading, time, urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

BIN = os.environ.get("CST_AGENT", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "cst-agent"))
SEEN = []   # the full last user message of every request


def same_ws(p):
    """The stored workspace path, compared the way the platform wrote it: under
    wine the agent is a Windows program and stores `z:/tmp/...` for `/tmp/...`."""
    if os.path.realpath(ws) == os.path.realpath(p):
        return True
    if os.environ.get("CST_E2E_WINE") == "1":
        q = p.replace("\\", "/")
        if len(q) > 1 and q[1] == ":":
            q = q[2:]
        return q.rstrip("/") == ws.rstrip("/")
    return False


class Api(BaseHTTPRequestHandler):
    """Answers "好的"; a prompt with "slow" takes 2 s."""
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
        req = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or b"{}")
        users = [m.get("content") for m in req.get("messages", []) if m.get("role") == "user"]
        last = users[-1] if users and isinstance(users[-1], str) else ""
        SEEN.append(last)
        if "slow" in last:
            time.sleep(2)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        for o in ({"delta": {"role": "assistant", "content": "好的"}},
                  {"delta": {}, "finish_reason": "stop"}):
            chunk = {"id": "x", "object": "chat.completion.chunk", "model": "deepseek-flash",
                     "choices": [dict(index=0, **o)]}
            self.wfile.write(b"data: " + json.dumps(chunk, ensure_ascii=False).encode() + b"\n\n")
            self.wfile.flush()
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
        time.sleep(0.1)
    return None


def call(base, path, obj=None, method=None):
    data = None if obj is None else json.dumps(obj).encode()
    req = urllib.request.Request(base + path, data=data, method=method or ("POST" if data else "GET"),
                                 headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read() or b"{}")
        except ValueError:
            return e.code, {}


def skill(ws, name, desc, body):
    d = os.path.join(ws, ".agent", "skills", name)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "SKILL.md"), "w", encoding="utf-8") as f:
        f.write("---\nname: %s\ndescription: %s\n---\n\n%s\n" % (name, desc, body))


api = ThreadingHTTPServer(("127.0.0.1", 0), Api)
threading.Thread(target=api.serve_forever, daemon=True).start()
ws = tempfile.mkdtemp(prefix="cst-ext-")
home = tempfile.mkdtemp(prefix="cst-home-")
skill(ws, "demo", "演示用的 skill", "DEMO-INSTRUCTIONS: 先说你好。")
env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=home + "/.config",
           XDG_DATA_HOME=home + "/.local/share", XDG_CACHE_HOME=home + "/.cache")
env.setdefault("CST_IDLE_RETRIES", "0")
# under wine name the config dir explicitly (see e2e_webui_settings.py)
if os.environ.get("CST_E2E_WINE") == "1":
    env.setdefault("WINEPREFIX", os.path.expanduser("~/.wine"))
    env["CST_CONFIG_DIR"] = home + "/.config/hermit"
for k in ("DEEPSEEK_API_KEY", "OPENAI_API_KEY", "CST_API_KEY"):
    env.pop(k, None)
log = open(ws + "/server.log", "w+")
proc = subprocess.Popen([BIN, "--web", "--web-port", "0", "--workspace", ws, "--new", "--api-key", "sk-x",
                         "--provider", "deepseek", "--model", "deepseek-flash",
                         "--api-base", "http://127.0.0.1:%d/v1" % api.server_address[1],
                         "--protocol", "native-eos", "--approval", "auto"],
                        stdout=log, stderr=subprocess.STDOUT, env=env)


def port():
    log.seek(0)
    for l in log.read().splitlines():
        if l.startswith("webui: http://127.0.0.1:"):
            return l.split(":")[3].split("/")[0]


def settings():
    for name in ("hermit", "cst-agent"):
        path = home + "/.config/%s/settings.json" % name
        try:
            with open(path, encoding="utf-8") as f:
                return json.load(f)
        except OSError:
            continue
    return {}


def busy(base):
    return call(base, "/api/state")[1].get("status_busy")


def turn(base, path, body):
    code, d = call(base, path, body)
    if code == 202:
        time.sleep(0.3)
        wait(lambda: not busy(base), 20)
    return code, d


try:
    base = "http://127.0.0.1:%s" % wait(port)

    # 1. the thinking switch
    st = call(base, "/api/state")[1]
    check(st.get("show_thinking") is False, "show_thinking starts off")
    check(call(base, "/api/config", {"show_thinking": "yes"})[0] == 400, "show_thinking must be a bool")
    code, _ = call(base, "/api/config", {"show_thinking": True})
    check(code == 200 and call(base, "/api/state")[1].get("show_thinking") is True, "show_thinking on")
    check(settings().get("show_thinking") is True, "show_thinking is saved in settings.json")
    call(base, "/api/config", {"show_thinking": False})
    check(settings() and not settings().get("show_thinking"), "and cleared again (%s)" % settings())

    # 2. the extensions listing
    code, ex = call(base, "/api/extensions")
    check(code == 200 and ex.get("enabled") is True and ex.get("trusted") is False,
          "extensions: enabled, not trusted (%s)" % code)
    # Built-in skills (forge, …) are listed too, so the assertions are about
    # the workspace's own entries rather than about the whole list.
    ws_skills = [s for s in ex.get("skills", []) if s.get("source") == "workspace"]
    names = [s["name"] for s in ws_skills]
    check(names == ["demo"] and ws_skills[0].get("desc") == "演示用的 skill",
          "the workspace skill is listed (%s)" % ex.get("skills"))
    roles = [r["name"] for r in ex.get("roles", [])]
    check("explore" in roles and all(r.get("source") for r in ex["roles"]), "built-in roles are listed (%s)" % roles)
    check(ex.get("mcp") == [] and ex.get("plugins") == [] and ex.get("runs") == [], "no MCP, plugins or runs")
    report = ex.get("report", "")
    # Built-in playbooks grow the skill count; accept any positive N skills.
    sk_n = report.split()[:1]
    check(ex.get("task_tool") is True and sk_n and sk_n[0].isdigit()
          and int(sk_n[0]) >= 1 and "skill" in report,
          "task tool on, report %r" % report)

    # 3. /skill
    code, d = turn(base, "/api/skill", {"name": "demo", "task": "做点事"})
    check(code == 202 and "DEMO-INSTRUCTIONS" in d.get("text", "") and d["text"].endswith("做点事"),
          "skill turn accepted (%s)" % code)
    check(SEEN and "DEMO-INSTRUCTIONS" in SEEN[-1] and "做点事" in SEEN[-1], "the model saw the skill and the task")
    code, d = turn(base, "/api/skill", {"name": "demo"})
    check(code == 202 and SEEN[-1].endswith("Apply this skill now."), "a skill without a task")
    check(call(base, "/api/skill", {"name": "nope"})[0] == 404, "unknown skill: 404")
    check(call(base, "/api/skill", {"name": "../demo"})[0] == 404, "skill ../demo: 404")
    check(call(base, "/api/skill", {})[0] == 400, "skill without a name: 400")
    check(call(base, "/api/skill", {"name": "x" * 100})[0] == 400, "a long skill name: 400")
    check(call(base, "/api/skill", {"name": "demo", "task": 5})[0] == 400, "a non-string task: 400")

    # 4. /init
    code, d = turn(base, "/api/init", {})
    check(code == 202 and "AGENTS.md" in d.get("text", ""), "init accepted (%s)" % code)
    check("AGENTS.md" in SEEN[-1], "the model saw the AGENTS.md prompt")

    # 5. trust and reload
    code, d = call(base, "/api/extensions/trust", {"on": True})
    check(code == 200 and d.get("trusted") is True, "trust the workspace (%s %s)" % (code, d))
    tw = settings().get("trusted_workspaces", [])
    check(any(same_ws(p) for p in tw), "settings.json lists it (%s)" % tw)
    check(call(base, "/api/extensions")[1].get("trusted") is True, "the listing says trusted")
    code, d = call(base, "/api/extensions/trust", {"on": False})
    check(code == 200 and d.get("trusted") is False and not settings().get("trusted_workspaces"),
          "untrust (%s)" % settings().get("trusted_workspaces"))
    check(call(base, "/api/extensions/trust", {"on": "yes"})[0] == 400, "trust needs a bool")
    skill(ws, "zeta", "第二个", "ZETA")
    code, d = call(base, "/api/extensions/reload", {})
    report = d.get("report", "")
    # Built-ins + demo + zeta; do not hard-code the count (playbooks grow it).
    sk_n = report.split()[:1]
    check(code == 200 and sk_n and sk_n[0].isdigit() and int(sk_n[0]) >= 2
          and "skill" in report,
          "reload sees the new skill (%s)" % d)
    listed = call(base, "/api/extensions")[1]["skills"]
    check([s["name"] for s in listed if s.get("source") == "workspace"] == ["demo", "zeta"],
          "both listed")

    # 5b. worker routing and budgets (.agent/workers.json)
    code, w = call(base, "/api/workers/config")
    check(code == 200 and w.get("orchestrate") is False and w.get("max_tasks") == 8,
          "worker defaults (%s %s)" % (code, w))
    for body, why in (({"max_steps": 0}, "a zero budget"),
                      ({"max_requests": "many"}, "a text budget"),
                      ({"profiles": {"w": {"provider": "nope", "model": "m"}}}, "an unknown provider"),
                      ({"profiles": {"w": {"provider": "deepseek"}}}, "a profile without a model"),
                      ({"roles": {"general": "missing"}}, "a role bound to no profile")):
        check(call(base, "/api/workers/config", body)[0] == 400, "400 for %s" % why)
    good = {"orchestrate": True, "max_steps": 12, "max_tasks": 4, "max_requests": 40,
            "profiles": {"worker": {"provider": "deepseek", "model": "deepseek-flash"}},
            "roles": {"explore": "worker"}}
    code, d = call(base, "/api/workers/config", good)
    check(code == 200, "worker config accepted (%s %s)" % (code, d))
    w = call(base, "/api/workers/config")[1]
    check(w.get("max_steps") == 12 and w.get("roles", {}).get("explore") == "worker",
          "and read back (%s)" % w)
    check(not os.path.exists(home + "/.config/hermit/workers.json"),
          "the workspace copy wins, no stray user file")
    check(call(base, "/api/workers/cancel", {"worker_id": "sub-9"})[0] == 404,
          "cancelling an unknown worker: 404")
    check(call(base, "/api/workers/config", {"max_steps": 0})[0] == 400
          and call(base, "/api/workers/config")[1].get("max_steps") == 12,
          "a bad worker body changed nothing")
    # back to inheriting the parent model, so the turn checks below see the
    # plain prompt path
    call(base, "/api/workers/config", {"orchestrate": False, "max_steps": 12,
                                       "max_tasks": 4, "max_requests": 40})

    # 5c. an isolated worktree that is not part of this workspace
    code, d = call(base, "/api/worktree", {"worktree": "/tmp/elsewhere/wt-1"})
    check(code == 409 and "belong" in d.get("output", ""), "a foreign worktree: 409 (%s)" % d.get("output"))
    code, d = call(base, "/api/worktree", {})
    check(code == 409, "no worktree path: 409")

    # 6. while a turn runs
    call(base, "/api/turn", {"text": "slow 慢一点"})
    time.sleep(0.4)
    check(call(base, "/api/extensions/reload", {})[0] == 409, "reload during a turn: 409")
    check(call(base, "/api/extensions/trust", {"on": True})[0] == 409, "trust during a turn: 409")
    check(call(base, "/api/skill", {"name": "demo"})[0] == 409, "skill during a turn: 409")
    check(call(base, "/api/init", {})[0] == 409, "init during a turn: 409")
    check(call(base, "/api/extensions")[0] == 200, "the listing works during a turn")
    check(call(base, "/api/config", {"show_thinking": True})[0] == 200, "the thinking switch works during a turn")
    check(call(base, "/api/workers/config", {"max_steps": 5})[0] == 409,
          "a worker config change during a turn: 409")
    check(call(base, "/api/worktree", {"worktree": "/tmp/elsewhere/wt-1"})[0] == 409,
          "worktree during a turn: 409")
    wait(lambda: not busy(base), 20)
    check(not settings().get("trusted_workspaces"), "the refused trust changed nothing")

    # 7. another workspace brings its own skills
    ws2 = tempfile.mkdtemp(prefix="cst-ext2-")
    skill(ws2, "other", "另一个工作区的", "OTHER")
    code, _ = call(base, "/api/workspace", {"path": ws2})
    ex = call(base, "/api/extensions")[1]
    # built-in skills are listed alongside the workspace's own
    own = [s["name"] for s in ex.get("skills", []) if s.get("source") == "workspace"]
    report = ex.get("report", "")
    sk_n = report.split()[:1]
    check(code == 200 and own == ["other"] and sk_n and sk_n[0].isdigit()
          and int(sk_n[0]) >= 1 and "skill" in report,
          "a workspace switch reloads the extensions (%s)" % report)
    code, d = turn(base, "/api/skill", {"name": "other"})
    check(code == 202 and "OTHER" in SEEN[-1], "and its skill runs")
    shutil.rmtree(ws2, ignore_errors=True)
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
    api.shutdown()
print("FAILED:", fails)
sys.exit(1 if fails else 0)
