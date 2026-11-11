#!/usr/bin/env python3
"""Extract a comparable token count from one agent's run log.

    python3 tokens.py <agent> <workspace-dir>

Prints a single integer, or nothing if the format was not recognised.  The
definition is deliberately blunt and identical for all three agents:

    billable tokens = sum over model calls of
                      (prompt tokens sent + completion tokens produced)

where prompt tokens include cache hits (a cached prompt token still occupies
the context window; counting only misses would flatter whichever agent caches
more aggressively).

Formats, as observed on the three binaries:
  hermit    <ws>/.agent/metrics/*.jsonl  {"type":"step","prompt_tokens":N,...}
  codex     stdout JSONL                 {"type":"turn.completed","usage":{...}}
  opencode  stdout JSONL                 {"type":"step_finish","part":{"tokens":{...}}}
"""
import json
import os
import sys


def from_metrics_file(path):
    """hermit: sum prompt+completion over every emitted step record."""
    prompt = completion = 0
    seen = 0
    if not os.path.exists(path):
        return None
    with open(path, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                rec = json.loads(line)
            except json.JSONDecodeError:
                continue
            if rec.get("type") != "step":
                continue
            seen += 1
            prompt += int(rec.get("prompt_tokens") or 0)
            completion += int(rec.get("completion_tokens") or 0)
    return (prompt + completion) if seen else None


def from_jsonl_stdout(path, kind):
    total = 0
    seen = 0
    if not os.path.exists(path):
        return None
    with open(path, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                rec = json.loads(line)
            except json.JSONDecodeError:
                continue
            if kind == "codex" and rec.get("type") == "turn.completed":
                u = rec.get("usage") or {}
                # responses API: input_tokens already includes cached_input_tokens
                total += int(u.get("input_tokens") or 0) + int(u.get("output_tokens") or 0)
                seen += 1
            elif kind == "opencode" and rec.get("type") == "step_finish":
                t = (rec.get("part") or {}).get("tokens") or {}
                if t.get("total") is not None:
                    total += int(t["total"])
                    seen += 1
    return total if seen else None


def main():
    if len(sys.argv) < 3:
        sys.exit("usage: tokens.py <hermit|codex|opencode> <workspace>")
    agent, ws = sys.argv[1], sys.argv[2]

    val = None
    if agent == "hermit":
        val = from_metrics_file(os.path.join(ws, ".metrics.jsonl"))
        if val is None:                       # fall back to the default location
            d = os.path.join(ws, ".agent", "metrics")
            if os.path.isdir(d):
                for name in sorted(os.listdir(d)):
                    v = from_metrics_file(os.path.join(d, name))
                    if v:
                        val = (val or 0) + v
    elif agent in ("codex", "opencode"):
        val = from_jsonl_stdout(os.path.join(ws, ".stdout"), agent)

    if val:
        print(val)


if __name__ == "__main__":
    main()
