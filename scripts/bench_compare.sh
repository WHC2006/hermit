#!/usr/bin/env bash
# Head-to-head benchmark: hermit vs another coding agent (default: opencode)
# on the same fixtures, same model, same timeout, same judge.
#
# Usage:
#   scripts/bench_compare.sh [fixture ...]
#
#   OPENCODE_BIN   path to the opencode binary      (default: `opencode`)
#   BENCH_MODEL    model id both sides must use     (default: deepseek-v4-pro)
#   BENCH_PROVIDER provider preset for hermit       (default: tokenhub)
#   BENCH_OAI_BASE OpenAI-compatible base URL       (default: TokenHub)
#   BENCH_KEY_ENV  env var holding the API key      (default: TOKENHUB_API_KEY)
#   BENCH_TIMEOUT  per-run seconds                  (default: 600)
#   BENCH_OUT      output dir                       (default: out/bench-<stamp>)
#
# Each fixture needs TASK.md + check.sh (see fixtures/). check.sh is the judge:
# it is run in the agent's workspace after the run and its exit code is the
# result. Nothing here trusts the agent's own claim of success.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HERMIT="${HERMIT_BIN:-$ROOT/hermit}"
OPENCODE="${OPENCODE_BIN:-opencode}"
MODEL="${BENCH_MODEL:-deepseek-v4-pro}"
PROVIDER="${BENCH_PROVIDER:-tokenhub}"
OAI_BASE="${BENCH_OAI_BASE:-https://tokenhub.tencentmaas.com/v1}"
KEY_ENV="${BENCH_KEY_ENV:-TOKENHUB_API_KEY}"
TIMEOUT_S="${BENCH_TIMEOUT:-600}"
OUT="${BENCH_OUT:-$ROOT/out/bench-$(date -u +%Y%m%dT%H%M%SZ)}"
FIXTURES="${*:-mini_calc test_fix_test multi_file_refactor makefile_tab big_file snake_cpp}"

[[ -x "$HERMIT" ]] || { echo "bench: build hermit first (make -j)" >&2; exit 65; }
command -v "$OPENCODE" >/dev/null 2>&1 ||
  [[ -x "$OPENCODE" ]] || { echo "bench: set OPENCODE_BIN to an opencode binary" >&2; exit 65; }

mkdir -p "$OUT/logs"

# opencode needs its provider declared; hermit knows TokenHub already.
export OPENCODE_CONFIG="$OUT/opencode.json"
cat >"$OPENCODE_CONFIG" <<EOF
{
  "\$schema": "https://opencode.ai/config.json",
  "provider": {
    "$PROVIDER": {
      "npm": "@ai-sdk/openai-compatible",
      "name": "$PROVIDER",
      "options": {
        "baseURL": "$OAI_BASE",
        "apiKey": "{env:$KEY_ENV}"
      },
      "models": { "$MODEL": { "name": "$MODEL" } }
    }
  }
}
EOF

run_one() { # agent fixture workspace
  local agent=$1 fix=$2 ws=$3 t0 t1 rc chk
  t0=$(date +%s)
  case $agent in
    hermit)
      timeout "$TIMEOUT_S" "$HERMIT" --headless --workspace "$ws" -N \
        -P "$PROVIDER" -m "deepseek/$MODEL" -A yolo -n 40 \
        -p "$(cat "$ROOT/fixtures/$fix/TASK.md")" \
        >"$OUT/logs/${agent}__${fix}.txt" 2>&1
      rc=$?
      ;;
    opencode)
      timeout "$TIMEOUT_S" "$OPENCODE" run --dir "$ws" --auto \
        -m "${PROVIDER}/${MODEL}" "$(cat "$ROOT/fixtures/$fix/TASK.md")" \
        >"$OUT/logs/${agent}__${fix}.txt" 2>&1
      rc=$?
      ;;
  esac
  t1=$(date +%s)
  ( cd "$ws" && timeout 120 ./check.sh ) \
    >"$OUT/logs/check__${agent}__${fix}.txt" 2>&1
  chk=$?
  printf '%s\t%s\t%s\t%s\t%s\n' "$agent" "$fix" "$rc" "$chk" "$((t1 - t0))" \
    | tee -a "$OUT/results.tsv"
}

printf 'agent\tfixture\tagent_rc\tcheck_rc\twall_s\n' >"$OUT/results.tsv"
for fix in $FIXTURES; do
  for agent in hermit opencode; do
    ws=$(mktemp -d "/tmp/bench-$agent-$fix.XXXXXX")
    cp -a "$ROOT/fixtures/$fix/." "$ws/"
    rm -rf "$ws/out" "$ws/.agent" "$ws/.baseline_green_ok"
    run_one "$agent" "$fix" "$ws"
    cp -a "$ws" "$OUT/ws-${agent}__${fix}" 2>/dev/null
    rm -rf "$ws"
  done
done

awk -F'\t' 'NR > 1 { s[$1] += $5; if ($4 == 0) p[$1]++;
                     printf "%-9s %-22s %s  %ss\n", $1, $2,
                            ($4 == 0 ? "pass" : "FAIL"), $5 }
END { printf "\n"; for (a in s) printf "%-9s %d passed, %ss total\n", a, p[a], s[a] }' \
  "$OUT/results.tsv"
echo "bench: results in $OUT"
