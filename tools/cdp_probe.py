"""Minimal CDP client over a hand-rolled WebSocket (no deps)."""
import base64, json, os, socket, struct, sys, urllib.request


def http_get(url):
    with urllib.request.urlopen(url, timeout=10) as r:
        return json.loads(r.read())


class WS:
    def __init__(self, url):
        rest = url.split("://", 1)[1]
        hostport, path = rest.split("/", 1)
        host, port = hostport.split(":")
        self.s = socket.create_connection((host, int(port)), timeout=20)
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            f"GET /{path} HTTP/1.1\r\nHost: {hostport}\r\nUpgrade: websocket\r\n"
            f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.s.sendall(req.encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            buf += self.s.recv(4096)
        assert b"101" in buf.split(b"\r\n")[0], buf[:200]

    def send(self, obj):
        data = json.dumps(obj).encode()
        hdr = bytearray([0x81])
        n = len(data)
        if n < 126:
            hdr.append(0x80 | n)
        elif n < 65536:
            hdr.append(0x80 | 126)
            hdr += struct.pack(">H", n)
        else:
            hdr.append(0x80 | 127)
            hdr += struct.pack(">Q", n)
        mask = os.urandom(4)
        hdr += mask
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        self.s.sendall(bytes(hdr) + masked)

    def _read(self, n):
        out = b""
        while len(out) < n:
            c = self.s.recv(n - len(out))
            if not c:
                raise EOFError
            out += c
        return out

    def recv(self):
        while True:
            b1, b2 = self._read(2)
            op = b1 & 0x0F
            n = b2 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self._read(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self._read(8))[0]
            payload = self._read(n)
            if op == 1:
                return json.loads(payload)
            if op == 8:
                raise EOFError


def evaluate(ws, expr, rid=1):
    ws.send({"id": rid, "method": "Runtime.evaluate",
             "params": {"expression": expr, "returnByValue": True, "awaitPromise": True}})
    while True:
        msg = ws.recv()
        if msg.get("id") == rid:
            res = msg.get("result", {})
            if "exceptionDetails" in res:
                return {"__error": res["exceptionDetails"].get("text")}
            return res.get("result", {}).get("value")


def connect(port="9333"):
    targets = http_get(f"http://127.0.0.1:{port}/json")
    page = next(t for t in targets if t.get("type") == "page")
    return WS(page["webSocketDebuggerUrl"])


if __name__ == "__main__":
    port = sys.argv[1] if len(sys.argv) > 1 else "9333"
    expr = sys.argv[2] if len(sys.argv) > 2 else "document.title"
    print(json.dumps(evaluate(connect(port), expr), ensure_ascii=False, indent=1))
