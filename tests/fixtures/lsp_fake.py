#!/usr/bin/env python3
"""A minimal language server, for tests/test_lsp.c.

It speaks real LSP framing (Content-Length headers on stdin/stdout) and
answers the four requests the `lsp` tool makes, so the client is exercised
without clangd/gopls/pylsp installed:

  initialize                  → capabilities
  textDocument/didOpen        → publishDiagnostics (2 when the text has BROKEN)
  textDocument/hover          → a markdown code block
  textDocument/definition     → one Location at line 1, column 5
  textDocument/documentSymbol → one function
  shutdown / exit

Anything else gets an error response, which is also worth testing once.
"""
import json
import sys


def read_msg():
    hdr = b""
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            return None
        if line in (b"\r\n", b"\n"):
            break
        hdr += line
    size = 0
    for line in hdr.split(b"\r\n"):
        if line.lower().startswith(b"content-length:"):
            size = int(line.split(b":")[1])
    body = b""
    while len(body) < size:
        chunk = sys.stdin.buffer.read(size - len(body))
        if not chunk:
            return None
        body += chunk
    return json.loads(body)


def send(obj):
    data = json.dumps(obj).encode()
    out = sys.stdout.buffer
    out.write(b"Content-Length: %d\r\n\r\n" % len(data))
    out.write(data)
    out.flush()


def main():
    uri = ""
    while True:
        msg = read_msg()
        if msg is None:
            return
        method = msg.get("method")
        mid = msg.get("id")
        if method == "initialize":
            send({"jsonrpc": "2.0", "id": mid,
                  "result": {"capabilities": {"textDocumentSync": 1}}})
        elif method == "initialized":
            pass
        elif method == "textDocument/didOpen":
            doc = msg["params"]["textDocument"]
            uri = doc["uri"]
            diags = []
            if "BROKEN" in doc.get("text", ""):
                diags = [
                    {"range": {"start": {"line": 2, "character": 2},
                               "end": {"line": 2, "character": 8}},
                     "severity": 1, "source": "fake", "code": "E1",
                     "message": "expected ';' before '}'"},
                    {"range": {"start": {"line": 5, "character": 0},
                               "end": {"line": 5, "character": 3}},
                     "severity": 2, "source": "fake",
                     "message": "unused variable 'x'"},
                ]
            send({"jsonrpc": "2.0", "method": "textDocument/publishDiagnostics",
                  "params": {"uri": uri, "diagnostics": diags}})
        elif method == "textDocument/hover":
            send({"jsonrpc": "2.0", "id": mid,
                  "result": {"contents": {"kind": "markdown",
                                          "value": "```c\nint add(int a, int b)\n```"}}})
        elif method == "textDocument/definition":
            send({"jsonrpc": "2.0", "id": mid,
                  "result": [{"uri": uri,
                              "range": {"start": {"line": 0, "character": 4},
                                        "end": {"line": 0, "character": 7}}}]})
        elif method == "textDocument/documentSymbol":
            send({"jsonrpc": "2.0", "id": mid,
                  "result": [{"name": "add", "kind": 12,
                              "range": {"start": {"line": 0, "character": 0},
                                        "end": {"line": 0, "character": 10}},
                              "children": []}]})
        elif method == "shutdown":
            send({"jsonrpc": "2.0", "id": mid, "result": None})
        elif method == "exit":
            return
        elif mid is not None:
            send({"jsonrpc": "2.0", "id": mid,
                  "error": {"code": -32601, "message": "no such method"}})


if __name__ == "__main__":
    main()
