"""WebUI per-provider API base override end to end.

  python3 scripts/e2e_webui_api_base.py      (CST_AGENT= picks the binary)

A provider's preset base URL is A. The UI can save an override B; the next
turn must actually go to B, the override must survive a restart, and clearing
it must go back to A. A rejected provider switch must roll the override back.
HOME / XDG_CONFIG_HOME point at a temporary directory.
"""
import json, os, shutil, subprocess, sys, tempfile, threading, time, urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

BIN = os.environ.get("CST_AGENT", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "hermit"))
A_REQS, B_REQS = [], []
GOOD_A, GOOD_B = "sk-a", "sk-b"


def send_json(h, code, obj):
    body = json.dumps(obj).encode()
    h.send_response(code)
    h.send_header("Content-Type", "application/json")
    h.send_header("Content-Length", str(len(body)))
    h.end_headers()
    h.wfile.write(body)


def sse_reply(h, model):
    h.send_response(200)
    h.send_header("Content-Type", "text/event-stream")
    h.end_headers()
    base = {"id": "x", "object": "chat.completion.chunk", "model": model}
    ev = {"choices": [{"index": 0, "delta": {"content": "ok"}}]}
    h.wfile.write(b"data: " + json.dumps(base | ev).encode() + b"\n\n")
    done = {"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]}
    h.wfile.write(b"data: " + json.dumps(base | done).encode() + b"\n\n")
    h.wfile.write(b"data: [DONE]\n\n")
    h.wfile.flush()


def make_handler(name, good_key, reqs):
    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def authed(self):
            return self.headers.get("Authorization", "") == "Bearer " + good_key

        def do_GET(self):
            reqs.append(("GET", self.path))
            if self.path.endswith("/models") and self.authed():
                return send_json(self, 200, {"data": [{"id": "fake-model"}]})
            if self.path.endswith("/models"):
                return send_json(self, 401, {"error": {"message": "invalid api key"}})
            send_json(self, 404, {"error": "not found"})

        def do_POST(self):
            n = int(self.headers.get("Content-Length", 0))
            body = json.loads(self.rfile.read(n) or b"{}")
            reqs.append(("POST", self.path, self.headers.get("Authorization", ""), body.get("model")))
            if not self.authed():
                return send_json(self, 401, {"error": {"message": "invalid api key"}})
            sse_reply(self, body.get("model") or "fake-model")

    return H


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


def call(base, path, obj=None):
    data = None if obj is None else json.dumps(obj).encode()
    req = urllib.request.Request(base + path, data=data,
                                 method="POST" if data is not None else "GET",
                                 headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=25) as r:
            return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        raw = e.read()
        try:
            return e.code, json.loads(raw or b"{}")
        except ValueError:
            return e.code, {}


def serve(handler):
    s = ThreadingHTTPServer(("127.0.0.1", 0), handler)
    threading.Thread(target=s.serve_forever, daemon=True).start()
    return s


api_a = serve(make_handler("a", GOOD_A, A_REQS))
api_b = serve(make_handler("b", GOOD_B, B_REQS))
A = "http://127.0.0.1:%d/v1" % api_a.server_address[1]
B = "http://127.0.0.1:%d/v1" % api_b.server_address[1]

ws = tempfile.mkdtemp(prefix="cst-base-ws-")
home = tempfile.mkdtemp(prefix="cst-base-home-")
cfgdir = home + "/.config/hermit"
os.makedirs(cfgdir, exist_ok=True)
with open(cfgdir + "/models.json", "w") as f:
    json.dump({"providers": {"localapi": {
        "api_base": A, "key_env": "LOCALAPI_KEY", "default_model": "fake-model"}}}, f)
env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=home + "/.config",
           XDG_DATA_HOME=home + "/.local/share", XDG_CACHE_HOME=home + "/.cache")
for k in ("LOCALAPI_KEY", "DEEPSEEK_API_KEY", "OPENAI_API_KEY", "CST_API_KEY"):
    env.pop(k, None)
env.setdefault("CST_IDLE_RETRIES", "0")
if os.environ.get("CST_E2E_WINE") == "1":
    env.setdefault("WINEPREFIX", os.path.expanduser("~/.wine"))
    env["CST_CONFIG_DIR"] = cfgdir
procs = []


def start(args, tag):
    log = open("%s/%s.log" % (ws, tag), "w+")
    p = subprocess.Popen([BIN, "--web", "--web-port", "0", "--workspace", ws] + args,
                         stdout=log, stderr=subprocess.STDOUT, env=env)
    procs.append((p, log))

    def port():
        log.seek(0)
        for l in log.read().splitlines():
            if l.startswith("webui: http://127.0.0.1:"):
                return l.split(":")[3].split("/")[0]
    pt = wait(port)
    return p, "http://127.0.0.1:%s" % pt


def stop(p):
    p.terminate()
    try:
        p.wait(20)
    except subprocess.TimeoutExpired:
        p.kill()
        check(False, "server hung on SIGTERM")
    check(p.returncode is not None and p.returncode < 128, "clean exit (%s)" % p.returncode)


try:
    p, base = start(["--new", "--provider", "localapi", "--api-key", GOOD_A,
                     "--model", "fake-model", "--approval", "auto"], "first")
    code, d = call(base, "/api/provider", {"name": "localapi", "key": GOOD_A})
    check(code == 200 and d.get("api_base") == A, "provider + key saved at A")

    code, d = call(base, "/api/config", {"api_base": B + "/"})
    check(code == 200 and d.get("ok"), "POST /api/config api_base B")
    code, s = call(base, "/api/state")
    check(s.get("api_base") == B, "state shows the override without the trailing slash")
    check(s.get("key_set") is True and s.get("need_key") is False, "state: key set, need_key false")
    code, s = call(base, "/api/state")
    check(s.get("need_key") is False, "need_key stays false with a key")
    code, d = call(base, "/api/providers")
    lp = next((x for x in d.get("providers", []) if x["name"] == "localapi"), {})
    check(lp.get("api_base") == B and lp.get("default_api_base") == A
          and lp.get("api_base_custom") is True, "providers: override B, default A, custom")

    code, d = call(base, "/api/config", {"api_base": "ftp://example.com/v1"})
    check(code == 400, "a non-http base is a 400")
    code, d = call(base, "/api/config", {"api_base": "http://"})
    check(code == 400, "a base with no host is a 400")

    # The turn must actually reach B, not A.
    a0, b0 = len(A_REQS), len(B_REQS)
    code, d = call(base, "/api/turn", {"text": "hi B"})
    check(code == 202, "turn accepted on the overridden base")
    wait(lambda: any(r[0] == "POST" for r in B_REQS[b0:]), 20)
    check(len(B_REQS) > b0, "the turn reached the override host B")
    check(len(A_REQS) == a0, "the turn did not reach the preset host A")

    # A rejected switch must not leave a half-applied base.
    code, d = call(base, "/api/provider", {"name": "localapi", "key": "sk-wrong",
                                           "api_base": A})
    check(code == 401, "a wrong key is rejected (%s)" % code)
    code, s = call(base, "/api/state")
    check(s.get("api_base") == B, "rejected switch rolled the base back to B")
    code, d = call(base, "/api/providers")
    lp = next((x for x in d.get("providers", []) if x["name"] == "localapi"), {})
    check(lp.get("api_base") == B, "providers still shows B after the failed switch")

    # A switch with a good key and a new base applies both.
    code, d = call(base, "/api/provider", {"name": "localapi", "key": GOOD_B,
                                           "api_base": B})
    check(code == 200 and d.get("api_base") == B, "provider switch with key and base B")
    check("localapi.api_key=" + GOOD_B in open(cfgdir + "/credentials").read(),
          "the new key was saved")
    stop(p)

    # Restart with no --provider / --api-base: settings.json must supply both.
    p, base = start(["--new"], "second")
    code, s = call(base, "/api/state")
    check(s.get("provider") == "localapi" and s.get("api_base") == B
          and s.get("key_set") is True and s.get("model") == "fake-model",
          "restart: provider/base/key/model remembered (%s %s)" % (s.get("provider"), s.get("api_base")))
    code, d = call(base, "/api/providers")
    lp = next((x for x in d.get("providers", []) if x["name"] == "localapi"), {})
    check(lp.get("api_base") == B and lp.get("api_base_custom") is True,
          "restart: providers list has the saved override")

    # Clearing the override returns to the preset.
    code, d = call(base, "/api/config", {"api_base": ""})
    check(code == 200, "POST /api/config api_base '' resets")
    code, s = call(base, "/api/state")
    check(s.get("api_base") == A, "reset used the preset base A")
    code, d = call(base, "/api/providers")
    lp = next((x for x in d.get("providers", []) if x["name"] == "localapi"), {})
    check(lp.get("api_base") == A and lp.get("api_base_custom") is False,
          "reset cleared the override flag")
    s_json = open(cfgdir + "/settings.json").read()
    check("api_bases" not in s_json or '"localapi"' not in s_json.split("api_bases")[1],
          "settings.json no longer carries the override")
    stop(p)
finally:
    for p, log in procs:
        if p.poll() is None:
            p.kill()
        log.close()
    shutil.rmtree(ws, ignore_errors=True)
    shutil.rmtree(home, ignore_errors=True)
print("FAILED:", fails)
sys.exit(1 if fails else 0)
