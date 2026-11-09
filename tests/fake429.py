#!/usr/bin/env python3
"""Fake OpenAI-compatible endpoint that answers 429 then 200, to prove the
rate-limit path: Retry-After is honoured, the retry happens, the stream lands.

Usage: fake429.py PORT [n429] [retry_after_seconds]
Prints one JSON line per request so a test can assert on the sequence.
"""
import json
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18099
N429 = int(sys.argv[2]) if len(sys.argv) > 2 else 1
RETRY_AFTER = sys.argv[3] if len(sys.argv) > 3 else "1"

state = {"n": 0}
lock = threading.Lock()


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(n) if n else b""
        with lock:
            state["n"] += 1
            k = state["n"]
        print(json.dumps({"req": k, "path": self.path,
                          "bytes": len(body)}), flush=True)
        if k <= N429:
            payload = json.dumps({
                "error": {
                    "message": "Token usage exceeds the current model TPM "
                               "(tokens per minute) limit 1000000. Please "
                               "reduce the request frequency or contact "
                               "Tencent Cloud support to request a higher "
                               "limit."}}
            ).encode()
            self.send_response(429)
            if RETRY_AFTER:
                self.send_header("Retry-After", RETRY_AFTER)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return
        chunks = [
            'data: {"choices":[{"index":0,"delta":{"content":"4"}}]}\n\n',
            'data: {"choices":[{"index":0,"delta":{"content":""},'
            '"finish_reason":"stop"}]}\n\n',
            "data: [DONE]\n\n",
        ]
        blob = "".join(chunks).encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(blob)))
        self.end_headers()
        self.wfile.write(blob)


if __name__ == "__main__":
    srv = ThreadingHTTPServer(("127.0.0.1", PORT), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    print(json.dumps({"listening": PORT}), flush=True)
    try:
        while True:
            time.sleep(0.2)
    except KeyboardInterrupt:
        pass
