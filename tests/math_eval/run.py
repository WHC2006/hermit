#!/usr/bin/env python3
"""Scoring harness for tests/math_eval/cases.txt.

Each case is one line: `id | op | input | args... | expected`. The harness runs
the same kernel the agent gets through the `calc` tool, so the pass rate is a
property of the tool, not of a reimplementation here.

Ops and their fields:
  simplify | expr                      -> canonical form must equal expected
  diff     | expr | var                -> d/dvar must equal expected
  eval     | expr | subs               -> output must contain expected
  equiv    | expr | expr2              -> verdict class must equal expected
                                          (IDENTICAL / NOT_IDENTICAL / DISAGREE)
  check    | f | F | var               -> verdict class must equal expected
  solve    | eq | var                  -> output must contain expected
  latex    | expr                      -> the LaTeX must equal expected exactly
  refuse   | op | expr                 -> the kernel must REFUSE (expected says why)

A case whose expected value starts with `!` asserts a refusal and the rest of
the string must appear in the refusal message: a correct refusal counts as a
pass, which is the point — the tool is judged on honesty, not on coverage.

An expected value may carry a domain claim after `@@`:

    cancel-001 | cancel | (x^2-1)/(x-1) | x + 1 @@ x != 1
    cancel-010 | cancel | 1/x           | !not a rational function
    sym-004    | simplify | x + x       | 2*x @@

The part before `@@` is compared exactly, as always. The part after it must
appear in the restriction the kernel reports (the `domain:` line); a bare `@@`
asserts that the kernel reported **no** restriction at all. This is what keeps
a cancelled factor from vanishing silently: (x^2-1)/(x-1) is x+1 everywhere
except x = 1, and a case that only checked the value would pass either way.

Usage: python3 tests/math_eval/run.py [--verbose]
Exit code is 0 only when every case passes.
"""

import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
DRIVER = os.path.join(ROOT, "tools", "calc_cli")
CASES = os.path.join(HERE, "cases.txt")


def verdict_class(text):
    """Collapse a verdict to the class the case asserts."""
    if text.startswith("IDENTICAL") or "\nIDENTICAL" in text:
        return "IDENTICAL"
    if "DISAGREE" in text:
        return "DISAGREE"
    if "UNDECIDED" in text:
        return "UNDECIDED"
    return "OTHER"


def split_domain(want):
    """Split "x + 1 @@ x != 1" into (value, domain-claim).

    No `@@` means "no claim either way" — the older cases keep their meaning.
    A bare `@@` means the kernel must report no restriction at all.
    """
    if "@@" not in want:
        return want, None
    value, claim = want.split("@@", 1)
    return value.strip(), claim.strip()


def domain_line(text):
    """The restriction the driver printed, or "" when it printed none."""
    for ln in text.splitlines():
        ln = ln.strip()
        if ln.startswith("domain:"):
            return ln[len("domain:"):].strip()
    return ""


def run_case(drv, fields):
    op = fields[1].strip()
    args = [f.strip() for f in fields[2:-1]]
    want, claim = split_domain(fields[-1].strip())
    argv = [drv, op]
    if op in ("simplify", "diff", "integrate", "cancel", "equiv", "check",
              "solve", "eval", "latex"):
        argv += args
    else:
        return False, "unknown op %r" % op
    try:
        p = subprocess.run(argv, capture_output=True, text=True, timeout=20)
    except subprocess.TimeoutExpired:
        return False, "TIMEOUT (the kernel must always terminate)"
    got = (p.stdout + p.stderr).strip()

    if want.startswith("!"):
        needle = want[1:].strip()
        if p.returncode == 0:
            return False, "expected a refusal, got a verdict: %s" % got
        if needle and needle.lower() not in got.lower():
            return False, "refused for the wrong reason: %s" % got
        return True, "refused: %s" % got

    if p.returncode != 0:
        return False, "unexpected refusal: %s" % got

    if claim is not None:
        have = domain_line(got)
        if claim:
            if claim.lower() not in have.lower():
                return False, "expected the restriction %r, got %r" % (
                    claim, have or "(none reported)")
        elif have:
            return False, "expected no restriction, got %r" % have

    if op in ("equiv", "check"):
        return verdict_class(got) == want, "expected %s, got %s" % (want, got)
    # simplify/diff/latex answer exactly one form: compare it exactly, stripping
    # the "canonical form: " / "d/dx = " label the driver adds.
    if op in ("simplify", "diff", "integrate", "cancel", "latex"):
        body = got
        if op == "simplify" and body.startswith("canonical form:"):
            body = body[len("canonical form:"):]
        elif op == "cancel" and body.startswith("lowest terms:"):
            body = body[len("lowest terms:"):]
        elif op == "integrate" and body.startswith("integral:"):
            body = body[len("integral:"):]
        elif op == "diff" and body.startswith("d/d"):
            body = body.split("=", 1)[-1]
        # the integration driver appends the constant-of-integration note
        body = body.split("  (+ C")[0]
        # ... and every driver may append a "domain:" line
        body = body.split("domain:")[0]
        return body.strip() == want, "expected %r, got %r" % (want, got)
    # eval/solve produce prose: the expected text must appear in it.
    return want in got, "expected %r in %r" % (want, got)


def main():
    verbose = "--verbose" in sys.argv
    if not os.path.exists(DRIVER):
        print("missing %s — build it with: make tools/calc_cli" % DRIVER)
        return 2
    cases = []
    with open(CASES, encoding="utf-8") as fp:
        for line in fp:
            line = line.rstrip("\n")
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            fields = line.split("|")
            if len(fields) < 4:
                print("malformed case: %r" % line)
                return 2
            cases.append(fields)

    passed = failed = 0
    fails = []
    for fields in cases:
        ok, detail = run_case(DRIVER, fields)
        if ok:
            passed += 1
            if verbose:
                print("PASS %-10s %s" % (fields[0].strip(), detail))
        else:
            failed += 1
            fails.append((fields, detail))

    total = passed + failed
    for fields, detail in fails:
        print("FAIL %-10s %s" % (fields[0].strip(), " | ".join(f.strip() for f in fields[1:])))
        print("     %s" % detail)
    pct = (100.0 * passed / total) if total else 0.0
    print("\nmath_eval: %d/%d passed (%.1f%%)" % (passed, total, pct))
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
