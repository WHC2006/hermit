#!/usr/bin/env python3
"""Stream-stress the TUI without pyte: slow SSE deltas + UI slash spam.

Drives ./hermit in a pty against a local fake OpenAI server that dribbles
many UTF-8 / emoji chunks. While the turn streams, send /status (busy_ok)
and a non-slash steer line so push_system_line races the worker. Exit 0 if
the process does not die of SIGSEGV/SIGABRT; else 1.

  CST_BIN=./hermit python3 scripts/tui_keys/stream_stress.py
"""
from __future__ import annotations

import fcntl
import json
import os
import pty
import select
import signal
import struct
import sys
import tempfile
import termios
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
BIN = os.environ.get("CST_BIN") or os.path.join(ROOT, "hermit")
if not os.path.isfile(BIN):
    BIN = os.path.join(ROOT, "cst-agent")

CHUNKS = [
    "你好世界",
    " — streaming ",
    "中文与 emoji ",
    "👨‍💻",
    " and more text " * 4,
    "零宽\u200d连接",
    "尾部。",
]


class SlowH(BaseHTTPRequestHandler):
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
        self.rfile.read(n)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def ev(o):
            try:
                self.wfile.write(b"data: " + json.dumps(o).encode() + b"\n\n")
                self.wfile.flush()
            except BrokenPipeError:
                raise

        base = {
            "id": "x",
            "object": "chat.completion.chunk",
            "model": "deepseek-flash",
        }
        try:
            ev({**base, "choices": [{"index": 0, "delta": {"role": "assistant"}}]})
            for c in CHUNKS:
                time.sleep(0.06)
                ev({**base, "choices": [{"index": 0, "delta": {"content": c}}]})
                for i in range(6):
                    time.sleep(0.03)
                    ev(
                        {
                            **base,
                            "choices": [
                                {
                                    "index": 0,
                                    "delta": {"content": "块%d中文 " % i},
                                }
                            ],
                        }
                    )
            ev(
                {
                    **base,
                    "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
                    "usage": {
                        "prompt_tokens": 10,
                        "completion_tokens": 40,
                        "total_tokens": 50,
                    },
                }
            )
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        except BrokenPipeError:
            return


def pump(fd, raw_holder, t=0.3):
    end = time.time() + t
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], max(0.0, end - time.time()))
        if not r:
            continue
        try:
            d = os.read(fd, 65536)
        except OSError:
            return False
        if not d:
            return False
        raw_holder[0] += d
    return True


def main() -> int:
    if not os.path.isfile(BIN):
        print("no binary at", BIN, file=sys.stderr)
        return 2
    srv = ThreadingHTTPServer(("127.0.0.1", 0), SlowH)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    base = "http://127.0.0.1:%d/v1" % srv.server_address[1]
    print("fakeapi", base)

    home = tempfile.mkdtemp(prefix="hermit-stress-home-")
    ws = tempfile.mkdtemp(prefix="hermit-stress-ws-")
    env = dict(os.environ)
    env.update(
        {
            "TERM": "xterm-256color",
            "HOME": home,
            "XDG_CONFIG_HOME": os.path.join(home, ".config"),
            "LANG": "C.UTF-8",
            "LC_ALL": "C.UTF-8",
            "CST_PROVIDER": "deepseek",
            "DEEPSEEK_API_KEY": "sk-dummy-test",
            "CST_METRICS": "0",
            "HERMIT_METRICS": "0",
        }
    )

    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(ws)
        os.execve(
            BIN,
            [
                BIN,
                "-N",
                "-P",
                "deepseek",
                "-b",
                base,
                "-k",
                "sk-dummy-test",
                "-m",
                "deepseek-flash",
            ],
            env,
        )

    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 120, 0, 0))
    raw = [b""]
    alive = pump(fd, raw, 2.0)
    print("boot bytes", len(raw[0]), "alive", alive)

    os.write(fd, "请流式输出一段含 emoji 的中文说明\r".encode())
    for i in range(20):
        if not pump(fd, raw, 0.12):
            alive = False
            break
        try:
            if i % 3 == 0:
                os.write(fd, b"/status\r")
            elif i % 3 == 1:
                os.write(fd, b"steer note while busy\r")
            elif i == 10:
                fcntl.ioctl(
                    fd, termios.TIOCSWINSZ, struct.pack("HHHH", 36, 80, 0, 0)
                )
                os.kill(pid, signal.SIGWINCH)
            elif i == 14:
                os.write(fd, b"/retry\r")
        except OSError:
            alive = False
            break
    pump(fd, raw, 1.5)

    try:
        os.kill(pid, 0)
        still = True
    except OSError:
        still = False

    status = None
    if still:
        try:
            os.write(fd, b"/quit\r")
        except OSError:
            pass
        pump(fd, raw, 0.6)
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass
        try:
            _, status = os.waitpid(pid, 0)
        except ChildProcessError:
            status = None
    else:
        try:
            _, status = os.waitpid(pid, 0)
        except ChildProcessError:
            status = None

    crashed = False
    sig = None
    if status is not None and os.WIFSIGNALED(status):
        sig = os.WTERMSIG(status)
        crashed = sig in (signal.SIGSEGV, signal.SIGABRT, signal.SIGBUS)

    text = raw[0].decode("utf-8", "replace")
    print(
        "bytes",
        len(raw[0]),
        "still_at_end",
        still,
        "crashed",
        crashed,
        "sig",
        sig,
    )
    if "not available while the agent is working" in text:
        print("busy_ok: mutating slash blocked while busy (good)")
    if "HERMIT" not in text and "hermit" not in text.lower():
        print("WARN: no HERMIT chrome seen; boot may have failed")
        if len(raw[0]) < 100:
            crashed = True
    # Streaming evidence: fake chunks or Chinese reply fragments.
    if any(x in text for x in ("你好", "streaming", "块0", "块1", "reply")):
        print("stream paint: saw model output on screen")
    if crashed:
        print("FAIL: TUI died under stream stress", file=sys.stderr)
        print(text[-800:], file=sys.stderr)
        return 1
    print("stream_stress: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
