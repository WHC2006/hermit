#!/usr/bin/env python3
"""Drive the cst_i128 conversion of math_kernel.c from compiler diagnostics.

The operators a struct does not have show up as a small set of diagnostic
shapes. This script reads gcc's output for a 32-bit syntax-only build and
rewrites the offending line, one line at a time, for the shapes that are
unambiguous:

  a OP <int literal>          -> cst_i128_cmp / cst_i128_eq
  <int literal> OP a          -> same, operands swapped
  -a.n / -a->x.n              -> cst_i128_neg
  i128 x = <literal>          -> cst_i128_from_i64(<literal>)

Anything it cannot classify is reported and left alone, so the remaining
handful can be fixed by hand with the line number in hand. Running it
repeatedly converges: each pass fixes what it recognises and the compiler
finds the next layer (a fix can expose another expression on the same line).

The reason this is safe to do mechanically at all: the semantic check is not
the rewrite, it is tests/test_math_kernel. The rewrite only has to compile;
the 173 exactness checks decide whether it is right.

Usage: scripts/fix_i128.py <build-command-file> [--apply]
"""

import re
import subprocess
import sys

SRC = "src/math_kernel.c"
LIT = r"-?\d+(?:[lLuU]*)"
# A 128-bit-ish operand: a name, possibly a field or arrow access.
OPERAND = r"[A-Za-z_]\w*(?:\[[^\]]*\]|(?:\.|->)\w+)*"


def as_lit(v: str) -> str:
    return f"cst_i128_from_i64({v.rstrip('lLuU')})"


def mul_div_mod(a: str, op: str, b: str) -> str:
    """a * b -> an overflow-checked call. In an expression context the result
    is what matters, so the throwaway target is a compound literal."""
    fn = {"*": "cst_i128_mul", "/": "cst_i128_div", "%": "cst_i128_mod"}[op]
    if op == "*":
        return f"cst_i128_mul_expr({a}, {b})"
    return f"{fn}({a}, {b})"


def wrap_arg(line: str, fn: str, pos: int) -> str:
    """Wrap the pos'th argument of fn(...) in cst_i128_from_i64 when it is a
    bare integer literal. Only top-level commas count, so nested calls on the
    same line are left intact."""
    out = []
    i = 0
    needle = fn + "("
    while True:
        j = line.find(needle, i)
        if j < 0:
            out.append(line[i:])
            break
        # Do not match a longer identifier ending in fn.
        if j > 0 and (line[j - 1].isalnum() or line[j - 1] in "_."):
            out.append(line[i:j + len(needle)])
            i = j + len(needle)
            continue
        out.append(line[i:j + len(needle)])
        i = j + len(needle)

        # Walk to the matching close paren, splitting on top-level commas.
        depth = 1
        args, cur = [], []
        while i < len(line) and depth:
            c = line[i]
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    break
            if c == "," and depth == 1:
                args.append("".join(cur))
                cur = []
                i += 1
                continue
            cur.append(c)
            i += 1
        args.append("".join(cur))

        if pos < len(args):
            a = args[pos].strip()
            if re.fullmatch(LIT, a) and "(" not in a:
                args[pos] = args[pos].replace(a, as_lit(a), 1)
        out.append(",".join(args))
        if i < len(line):
            out.append(line[i])
            i += 1
    return "".join(out)


def rewrite_line(line: str, note: str) -> str:
    """Rewrite one source line. Returns it unchanged when unsure."""
    orig = line
    note_l = note.lower()

    # `a < 0`, `a == 1`, `1 < a`, ... only when the diagnostic is about a
    # comparison/equality on the struct type.
    if "binary" in note_l or "operands" in note_l:
        def l2r(m):
            lhs, op, lit = m.group(1), m.group(2), m.group(3)
            if op == "==":
                return f"cst_i128_eq({lhs}, {as_lit(lit)})"
            if op == "!=":
                return f"!cst_i128_eq({lhs}, {as_lit(lit)})"
            return f"(cst_i128_cmp({lhs}, {as_lit(lit)}) {op[0]} 0)"

        def r2l(m):
            lit, op, rhs = m.group(1), m.group(2), m.group(3)
            if op == "==":
                return f"cst_i128_eq({as_lit(lit)}, {rhs})"
            if op == "!=":
                return f"!cst_i128_eq({as_lit(lit)}, {rhs})"
            return f"(cst_i128_cmp({as_lit(lit)}, {rhs}) {op[0]} 0)"

        line = re.sub(rf"({OPERAND})\s*(==|!=|<=|>=|<|>)\s*({LIT})\b", l2r, line)
        line = re.sub(rf"(?<![\w.>])({LIT})\s*(==|!=|<=|>=|<|>)\s*({OPERAND})", r2l, line)

    # Arithmetic between two 128-bit operands: C has no operator for a struct,
    # so any `a * b`, `a / b`, `a % b` on coefficients has to become a call.
    if "invalid operands to binary" in note_l or "invalid operands" in note_l:
        line = re.sub(
            rf"(?<![\w.>])({OPERAND})\s*([*/%])\s*({OPERAND})(?![\w(])",
            lambda m: mul_div_mod(m.group(1), m.group(2), m.group(3)),
            line,
        )

    # Unary minus on a coefficient field.
    if "unary minus" in note_l or "negat" in note_l:
        line = re.sub(rf"-(?P<x>{OPERAND}\.(?:n|d))\b", r"cst_i128_neg(\g<x>)", line)

    # Calls that take a cst_i128 in a fixed position but are written with a
    # bare integer literal: rat_i(0), int_node(m, 1), i128_mul(x, 10, &o).
    if "实参类型不兼容" in note or "incompatible" in note_l:
        for fn, pos in (("rat_i", 0), ("int_node", 1), ("i128_mul", 1),
                        ("i128_add", 1), ("i128_sub", 1)):
            line = wrap_arg(line, fn, pos)

    # Integer-literal initialisers, including the `a = 0, b = 0;` form.
    def init_repl(m):
        ty, decls = m.group(1), m.group(2)
        parts = []
        for d in decls.split(","):
            d = d.strip()
            mm = re.fullmatch(rf"({OPERAND})\s*=\s*({LIT})", d)
            if mm:
                parts.append(f"{mm.group(1)} = {as_lit(mm.group(2))}")
            else:
                parts.append(d)
        return f"{ty} " + ", ".join(parts) + ";"

    line = re.sub(
        rf"\b(i128|u128)\s+((?:{OPERAND}\s*=\s*{LIT}\s*,?\s*)+);",
        init_repl,
        line,
    )
    return line


def main() -> int:
    apply = "--apply" in sys.argv
    build = subprocess.run(
        [
            "gcc", "-std=c11", "-Iinclude", "-I.gen",
            "-Ivendor/sashidown/include", "-Ivendor/cjson", "-Ivendor/monocypher",
            "-D_POSIX_C_SOURCE=200809L", "-D_DEFAULT_SOURCE",
            "-DCST_FORCE_SOFT128", "-fsyntax-only", "-fmax-errors=4000", SRC,
        ],
        capture_output=True, text=True,
    )
    errs = {}
    for line in build.stderr.splitlines():
        m = re.match(rf"^src/math_kernel\.c:(\d+):\d+: error: (.*)$", line)
        if m:
            errs.setdefault(int(m.group(1)), m.group(2))

    if not errs:
        print("no errors")
        return 0

    lines = open(SRC, encoding="utf-8").read().split("\n")
    fixed = 0
    for lineno in sorted(errs):
        idx = lineno - 1
        if idx >= len(lines):
            continue
        new = rewrite_line(lines[idx], errs[lineno])
        if new != lines[idx]:
            lines[idx] = new
            fixed += 1

    print(f"{len(errs)} error lines, rewrote {fixed}")
    if apply and fixed:
        open(SRC, "w", encoding="utf-8").write("\n".join(lines))
    elif not apply:
        # Show what would change, for the lines it could classify.
        shown = 0
        for lineno in sorted(errs):
            idx = lineno - 1
            if idx < len(lines) and rewrite_line(lines[idx], errs[lineno]) != lines[idx]:
                print(f"  {lineno}: {lines[idx].strip()[:100]}")
                shown += 1
                if shown >= 8:
                    break
    return 0


if __name__ == "__main__":
    sys.exit(main())
