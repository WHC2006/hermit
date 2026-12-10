#!/bin/sh
# Equivalence check for the software 128-bit integers in src/cst_i128.c.
#
# The 32-bit path only runs on targets that have no __int128, which is exactly
# where a wrong answer cannot be caught by compiling. So this builds the same
# source twice on the host -- once natively, once with CST_FORCE_SOFT128 -- and
# feeds both the same pseudorandom vectors, comparing every result including
# the overflow verdicts.
#
#   tests/i128_equiv.sh          # 3000 vectors
#   tests/i128_equiv.sh 100000   # longer run
#
# Exit status is 0 only when every case agrees.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
N=${1:-3000}
CC=${CC:-cc}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# A cross compiler ($CC=...-musl-gcc when packaging) links against a loader the
# host need not have, so the two binaries would build but not run. Probe once
# and fall back to -static, which those toolchains ship a libc for.
LDEXTRA=""
printf 'int main(void){return 0;}\n' >"$TMP/probe.c"
if ! "$CC" -o "$TMP/probe" "$TMP/probe.c" 2>/dev/null || ! "$TMP/probe" 2>/dev/null; then
  LDEXTRA="-static"
fi

"$CC" -O2 -std=c11 $LDEXTRA -I"$ROOT/include" -DCST_FORCE_SOFT128 \
  -o "$TMP/soft" "$ROOT/tests/i128_dump.c" "$ROOT/src/cst_i128.c"
"$CC" -O2 -std=c11 $LDEXTRA -I"$ROOT/include" \
  -o "$TMP/ref" "$ROOT/tests/i128_dump.c" "$ROOT/src/cst_i128.c"

# Vectors: mostly random 128-bit values, with a heavy bias toward the edges
# (0, 1, 2^63, 2^127, 2^128-1, ...) where the carry chains and the overflow
# verdicts live. A uniform sample would almost never produce the exact
# boundary cases, which is where the first version of the multiply was wrong.
python3 - "$N" > "$TMP/vectors.txt" <<'PY'
import random, sys

n = int(sys.argv[1])
random.seed(20261113)

EDGES = [
    0, 1, 2, 3, 0xFFFFFFFF, 0x100000000, 0x7FFFFFFFFFFFFFFF,
    0x8000000000000000, 0xFFFFFFFFFFFFFFFF,
    1 << 64, (1 << 64) + 1, (1 << 127) - 1, 1 << 127, (1 << 128) - 1,
    1 << 126, 1 << 96, 1 << 32, (1 << 63) - 1, 1 << 63,
]

def val():
    r = random.random()
    if r < 0.45:
        return random.choice(EDGES) & ((1 << 128) - 1)
    if r < 0.60:
        return random.getrandbits(64)
    if r < 0.75:
        return random.getrandbits(96)
    return random.getrandbits(128)

for _ in range(n):
    op = random.choice(["add", "sub", "mul", "divmod", "cmp"])
    a, b = val(), val()
    if op == "divmod" and b == 0:
        b = val() | 1
    print(f"{op} {a:032x} {b:032x}")

# Division by zero is a code path, not a random event.
print(f"divmod {'0' * 32} {'0' * 32}")
print(f"divmod {'1' * 32} {'0' * 32}")
PY

"$TMP/soft" < "$TMP/vectors.txt" > "$TMP/soft.out"
"$TMP/ref" < "$TMP/vectors.txt" > "$TMP/ref.out"

if cmp -s "$TMP/soft.out" "$TMP/ref.out"; then
  printf 'i128 equiv: OK (%s cases)\n' "$(wc -l < "$TMP/soft.out" | tr -d ' ')"
  exit 0
fi

echo "i128 equiv: MISMATCH" >&2
paste -d'|' "$TMP/vectors.txt" "$TMP/soft.out" "$TMP/ref.out" |
  awk -F'|' '$2 != $3 { printf "%d: %s | soft=%s | ref=%s\n", NR, $1, $2, $3 }' |
  head -20 >&2
exit 1
