#!/usr/bin/env python3
"""Suggest a deferred next-turn CoT nudge (request-only). Fail-open: any
error or empty stdout is ignored by the core."""
import json
import sys

try:
    env = json.load(sys.stdin)
except Exception:
    sys.exit(0)

# Observation-only demo: always offer a short act-now nudge after a successful
# turn. Real plugins should inspect session/tool history before suggesting.
if env.get("hook") != "turn_end":
    sys.exit(0)

print(
    json.dumps(
        {
            "action": "allow",
            "next_cot": (
                "If workspace work remains, call a tool now "
                "(read_file / edit_file / run_shell). "
                "Do not end by only telling the user what to run locally."
            ),
        }
    )
)
