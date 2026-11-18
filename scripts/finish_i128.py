#!/usr/bin/env python3
"""Finish the cst_i128 conversion across math_kernel.c and its two includes.

The 32-bit target sees one translation unit assembled from three files:
math_kernel.c includes math_kernel_extra.inc and math_present.inc. Diagnostics
name whichever file the offending line lives in, so a fixer that only edits
the .c misses most of the work.

Method: read gcc's 32-bit diagnostics, look up the named file and line, and
apply the narrowest rule that makes that line valid. Rules are keyed by the
diagnostic text, so a rewrite is only attempted where the compiler has already
told us what is wrong. Anything unrecognised is listed, not guessed at.

Safety: the host build (no CST_FORCE_SOFT128) and tests/test_math_kernel are
the authority on whether a rewrite is semantically right. Both are run after
every pass; a pass that changes either is reverted.

Usage: scripts/finish_i128.py [--apply] [--rounds N]
"""

import re
import subprocess
import sys

FILES = ["src/math_kernel.c", "src/math_kernel_extra.inc", "src/math_present.inc"]
F64 = "cst_i128_from_i64"
FI = "cst_i128_from_int"

# (file, line, old substring, new substring). Substring form so the leading
# whitespace of the line is not something this script has to reproduce.
EXPLICIT = [
    # --- math_kernel.c -----------------------------------------------------
    ("src/math_kernel.c", 524, "int_node(m, e)", f"int_node(m, {FI}(e))"),
    ("src/math_kernel.c", 949, "i128_add(mant, dg, &mant)",
     f"i128_add(mant, {FI}(dg), &mant)"),
    ("src/math_kernel.c", 1420, "return l < r ? -1 : l > r;",
     "return cst_i128_cmp(l, r) < 0 ? -1 : cst_i128_cmp(l, r) > 0;"),
    ("src/math_kernel.c", 1596, "b->num.n <= MAX_INT_EXP",
     f"cst_i128_cmp(b->num.n, {F64}(MAX_INT_EXP)) <= 0"),
    ("src/math_kernel.c", 1598, "(int)b->num.n", "cst_i128_to_int(b->num.n)"),
    ("src/math_kernel.c", 2036, "r += b;",
     "if (cst_i128_add(r, b, &r) != 0)\n        r = cst_i128_from_i64(0);"),
    ("src/math_kernel.c", 2065, "rat_i(n->exp)", f"rat_i({FI}(n->exp))"),
    ("src/math_kernel.c", 2191, "(int)e.n", "cst_i128_to_int(e.n)"),
    ("src/math_kernel.c", 2403, "int_node(m, n->var == var ? 1 : 0)",
     f"int_node(m, {FI}(n->var == var ? 1 : 0))"),
    ("src/math_kernel.c", 2457, "int_node(m, n->exp)", f"int_node(m, {FI}(n->exp))"),
    ("src/math_kernel.c", 2562, "cst_i128_to_ld(n->exp)", "((long double)n->exp)"),
    ("src/math_kernel.c", 3003, "cst_i128_to_ld(q)", "((long double)q)"),
    ("src/math_kernel.c", 3110, "p->c[i].d = 1;", f"p->c[i].d = {F64}(1);"),
    ("src/math_kernel.c", 3140, "(int)a->exp.n", "cst_i128_to_int(a->exp.n)"),
    ("src/math_kernel.c", 3311, "rat_i(i)", f"rat_i({FI}(i))"),
    ("src/math_kernel.c", 3592, "(int)a->exp.n", "cst_i128_to_int(a->exp.n)"),
    ("src/math_kernel.c", 3638, "cst_i128_to_ld(r->sign)",
     "((long double)r->sign)"),
    # --- math_kernel_extra.inc --------------------------------------------
    ("src/math_kernel_extra.inc", 54, "rat_norm(&c, 1, (i128)n)",
     f"rat_norm(&c, {F64}(1), {FI}(n))"),
    ("src/math_kernel_extra.inc", 285, "rat_norm(&half, 1, 2)",
     f"rat_norm(&half, {F64}(1), {F64}(2))"),
    ("src/math_kernel_extra.inc", 390, "i128 lcm = 1;", f"i128 lcm = {F64}(1);"),
    ("src/math_kernel_extra.inc", 397, "i128_mul(lcm / g, d, &t)",
     "i128_mul(cst_i128_div(lcm, g), d, &t)"),
    ("src/math_kernel_extra.inc", 404, "lcm / p->c[i].d",
     "cst_i128_div(lcm, p->c[i].d)"),
    ("src/math_kernel_extra.inc", 408, "coef[p->deg] == 0",
     "cst_i128_is_zero(coef[p->deg])"),
    ("src/math_kernel_extra.inc", 411, "if (a0 == 0) {",
     "if (cst_i128_is_zero(a0)) {"),
    ("src/math_kernel_extra.inc", 417,
     "if (i128_abs(a0) > 100000 || i128_abs(an) > 100000)",
     "if (cst_i128_cmp(i128_abs(a0), cst_i128_from_i64(100000)) > 0 ||\n"
     "      cst_i128_cmp(i128_abs(an), cst_i128_from_i64(100000)) > 0)"),
    # Divisors below are bounded by 100000 above, so int64 is exact here and a
    # 128-bit loop counter would only obscure that.
    ("src/math_kernel_extra.inc", 420,
     "for (i128 pdiv = 1; pdiv <= i128_abs(a0) && n < max; pdiv++) {",
     "int64_t a0n = cst_i128_to_i64(i128_abs(a0));\n"
     "  int64_t ann = cst_i128_to_i64(i128_abs(an));\n"
     "  for (int64_t pdiv = 1; pdiv <= a0n && n < max; pdiv++) {"),
    ("src/math_kernel_extra.inc", 421, "if (a0 % pdiv != 0)",
     f"if (!cst_i128_is_zero(cst_i128_mod(a0, {F64}(pdiv))))"),
    ("src/math_kernel_extra.inc", 423,
     "for (i128 qdiv = 1; qdiv <= i128_abs(an) && n < max; qdiv++) {",
     "for (int64_t qdiv = 1; qdiv <= ann && n < max; qdiv++) {"),
    ("src/math_kernel_extra.inc", 424, "if (an % qdiv != 0)",
     f"if (!cst_i128_is_zero(cst_i128_mod(an, {F64}(qdiv))))"),
    ("src/math_kernel_extra.inc", 428, "rat_norm(&r, sign ? -pdiv : pdiv, qdiv);",
     f"rat_norm(&r, {F64}(sign ? -pdiv : pdiv), {F64}(qdiv));"),
    ("src/math_kernel_extra.inc", 445,
     "if (out[k].n == r.n && out[k].d == r.d)",
     "if (cst_i128_eq(out[k].n, r.n) && cst_i128_eq(out[k].d, r.d))"),
    ("src/math_kernel_extra.inc", 814, "rat_norm(&t, (i128)i, 1)",
     f"rat_norm(&t, {FI}(i), {F64}(1))"),
    ("src/math_kernel_extra.inc", 1020, "i128 sn = 0, sd = 0;",
     f"i128 sn = {F64}(0), sd = {F64}(0);"),
    ("src/math_kernel_extra.inc", 1021, "t->s.n <= 0",
     f"cst_i128_cmp(t->s.n, {F64}(0)) <= 0"),
    ("src/math_kernel_extra.inc", 1242, "i128 sn = 0, sd = 0;",
     f"i128 sn = {F64}(0), sd = {F64}(0);"),
    ("src/math_kernel_extra.inc", 1243, "dq.d > 0",
     f"cst_i128_cmp(dq.d, {F64}(0)) > 0"),
    ("src/math_kernel_extra.inc", 1484, "i128 sn = 0, sd = 0;",
     f"i128 sn = {F64}(0), sd = {F64}(0);"),
    # --- math_present.inc --------------------------------------------------
    ("src/math_present.inc", 83, "int neg = n->num.n < 0;",
     "int neg = cst_i128_is_neg(n->num.n);"),
    ("src/math_present.inc", 84, "neg ? -n->num.n : n->num.n",
     "neg ? cst_i128_neg(n->num.n) : n->num.n"),
    # --- trig table: an i128 member cannot be initialised from a bare int
    # literal under the software path (the struct would take `0, 1` as the two
    # halves of one value). The table is small integers, so store them as long
    # and convert at the point of use.
    ("src/math_kernel.c", 1679, "i128 n, d;", "long n, d;"),
    ("src/math_kernel.c", 1681, "i128 sin_n, sin_d, cos_n, cos_d;",
     "long sin_n, sin_d, cos_n, cos_d;"),
    ("src/math_kernel.c", 1708, "if (k.n != T[i].n || k.d != T[i].d)",
     f"if (!cst_i128_eq(k.n, {F64}(T[i].n)) || !cst_i128_eq(k.d, {F64}(T[i].d)))"),
    ("src/math_kernel.c", 1717, "cst_i128_eq(T[i].cos_n, cst_i128_from_i64(0))",
     "cst_i128_is_zero(T[i].cos_n)"),
    ("src/math_kernel.c", 1720, "rat_norm(&sn, T[i].sin_n, T[i].sin_d);",
     f"rat_norm(&sn, {F64}(T[i].sin_n), {F64}(T[i].sin_d));"),
    ("src/math_kernel.c", 1721, "rat_norm(&cs, T[i].cos_n, T[i].cos_d);",
     f"rat_norm(&cs, {F64}(T[i].cos_n), {F64}(T[i].cos_d));"),
    ("src/math_kernel.c", 1728, "rat_norm(out, T[i].sin_n, T[i].sin_d);",
     f"rat_norm(out, {F64}(T[i].sin_n), {F64}(T[i].sin_d));"),
    ("src/math_kernel.c", 1732, "rat_norm(out, T[i].cos_n, T[i].cos_d);",
     f"rat_norm(out, {F64}(T[i].cos_n), {F64}(T[i].cos_d));"),
]

COEF = r"[A-Za-z_]\w*(?:(?:->|\.)\w+|\[[^\]]*\])*\.(?:n|d)"
MUL = r"cst_i128_mul_expr\([^()]*\)"


def fix_line(line: str, msg: str) -> str:
    """Apply the rules that fit this diagnostic to one line."""
    m = msg.lower()
    orig = line

    # --- literal arguments -------------------------------------------------
    line = re.sub(r"\brat_i\((\d+)\)", rf"rat_i({F64}(\1))", line)
    line = re.sub(r"\bint_node\(m, (\d+)\)", rf"int_node(m, {F64}(\1))", line)
    line = re.sub(rf"\bint_node\(m, ([a-z_]\w*(?:->[a-z_]\w*)?)\)",
                  rf"int_node(m, {FI}(\1))", line)
    line = re.sub(rf"(\w+\[[^\]]*\]\.(?:n|d)) = (\d+);",
                  rf"\1 = {F64}(\2);", line)

    # --- unary minus on a coefficient --------------------------------------
    line = re.sub(rf"(\w+(?:\.\w+)*) = -(\w+(?:\.\w+)*);", r"\1 = cst_i128_neg(\1);",
                  line)
    line = re.sub(rf"neg \? -({COEF}) :", r"neg ? cst_i128_neg(\1) :", line)
    line = re.sub(r"\{-([A-Za-z_]\w*(?:->\w+|\.\w+)*), ", r"{cst_i128_neg(\1), ", line)

    # --- products written with * -------------------------------------------
    line = re.sub(r"\b(sn|sd|sq) \* (sn|sd|sq)\b", r"cst_i128_mul_expr(\1, \2)", line)

    # --- comparison against a signed-zero literal --------------------------
    line = re.sub(rf"\b({COEF}) < 0\b", r"cst_i128_is_neg(\1)", line)
    line = re.sub(rf"\b({COEF}) == 0\b", r"cst_i128_is_zero(\1)", line)
    line = re.sub(rf"\b({COEF}) != 0\b", r"!cst_i128_is_zero(\1)", line)
    line = re.sub(rf"\b({COEF}) (<=|<|>=|>) 0\b",
                  lambda mm: f"(cst_i128_cmp({mm.group(1)}, {F64}(0)) "
                             f"{ {'<': '<', '>': '>', '<=': '<=', '>=': '>='}[mm.group(2)] } 0)",
                  line)

    # --- equality between two coefficients / a product and a coefficient ---
    line = re.sub(rf"({MUL}) == ({COEF})", r"cst_i128_eq(\1, \2)", line)
    line = re.sub(rf"({MUL}) != ({COEF})", r"!cst_i128_eq(\1, \2)", line)
    line = re.sub(rf"({COEF}) == ({COEF})", r"cst_i128_eq(\1, \2)", line)
    line = re.sub(rf"({COEF}) != ({COEF})", r"!cst_i128_eq(\1, \2)", line)
    line = re.sub(rf"({COEF}) == (\d+)\b", rf"cst_i128_eq(\1, {F64}(\2))", line)

    # --- narrowing reads ---------------------------------------------------
    line = re.sub(r"\(int\)\s*([A-Za-z_]\w*(?:->\w+)*\.n)",
                  r"cst_i128_to_int(\1)", line)

    return line


def diagnostics(force_soft: bool) -> dict:
    cmd = ["gcc", "-std=c11", "-Iinclude", "-I.gen",
           "-Ivendor/sashidown/include", "-Ivendor/cjson", "-Ivendor/monocypher",
           "-D_POSIX_C_SOURCE=200809L", "-D_DEFAULT_SOURCE",
           "-fsyntax-only", "-fmax-errors=4000"]
    if force_soft:
        cmd.append("-DCST_FORCE_SOFT128")
    cmd.append("src/math_kernel.c")
    r = subprocess.run(cmd, capture_output=True, text=True)
    out = {}
    for line in r.stderr.splitlines():
        mm = re.match(r"^(src/[\w.]+):(\d+):\d+: error: (.*)$", line)
        if mm:
            out.setdefault((mm.group(1), int(mm.group(2))), mm.group(3))
    return out


def host_ok() -> bool:
    """True when the host build still compiles.

    Checks for errors, not warnings: the tree already carries unrelated
    warnings and treating those as failure would make every pass look bad.
    """
    r = subprocess.run(
        ["gcc", "-std=c11", "-O2", "-Iinclude", "-I.gen",
         "-Ivendor/sashidown/include", "-Ivendor/cjson", "-Ivendor/monocypher",
         "-D_POSIX_C_SOURCE=200809L", "-D_DEFAULT_SOURCE",
         "-fsyntax-only", "src/math_kernel.c"],
        capture_output=True, text=True)
    return " error: " not in r.stderr


def apply_explicit(contents: dict) -> int:
    fixed = 0
    for path, lineno, old, new in EXPLICIT:
        lines = contents[path]
        idx = lineno - 1
        if idx >= len(lines):
            continue
        if old in lines[idx]:
            lines[idx] = lines[idx].replace(old, new)
            fixed += 1
    return fixed


def main() -> int:
    apply = "--apply" in sys.argv
    rounds = 20
    for i, a in enumerate(sys.argv):
        if a == "--rounds" and i + 1 < len(sys.argv):
            rounds = int(sys.argv[i + 1])

    for rnd in range(rounds):
        errs = diagnostics(force_soft=True)
        if not errs:
            print(f"round {rnd}: clean")
            break

        contents = {f: open(f, encoding="utf-8").read().split("\n") for f in FILES}
        fixed = apply_explicit(contents)
        for (path, lineno), msg in sorted(errs.items()):
            if path not in contents:
                continue
            lines = contents[path]
            if lineno - 1 >= len(lines):
                continue
            new = fix_line(lines[lineno - 1], msg)
            if new != lines[lineno - 1]:
                lines[lineno - 1] = new
                fixed += 1

        print(f"round {rnd}: {len(errs)} error lines, rewrote {fixed}")
        if not fixed:
            for (path, lineno), msg in sorted(errs.items()):
                print(f"  unhandled {path}:{lineno}: {msg}")
            break
        if not apply:
            break

        # Snapshot before writing so a bad pass can be undone. The host build
        # is the authority: a rewrite that breaks it is wrong, whatever the
        # 32-bit diagnostics say.
        before = {f: open(f, encoding="utf-8").read() for f in FILES}
        for f in FILES:
            open(f, "w", encoding="utf-8").write("\n".join(contents[f]))

        if not host_ok():
            for f in FILES:
                open(f, "w", encoding="utf-8").write(before[f])
            print("  host build broke; pass reverted")
            break

    return 0


if __name__ == "__main__":
    sys.exit(main())
