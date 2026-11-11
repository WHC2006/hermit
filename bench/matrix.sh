#!/usr/bin/env bash
# Run the whole matrix (or a slice of it) and print a scoreboard.
#
#   bench/matrix.sh                       # 3 agents x 3 models x 22 problems
#   bench/matrix.sh --agents hermit       # one agent
#   bench/matrix.sh --models glm-5.3      # one model
#   bench/matrix.sh --problems P01,P19    # specific problems
#   bench/matrix.sh --jobs 3              # cells in parallel (default 3)
#
# Results land in bench/results/<agent>-<model>.jsonl; summary.sh reads them.
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"

AGENTS="hermit codex opencode"
MODELS="glm-5.3 kimi-k3.1-pro deepseek/deepseek-flash"
PROBLEMS=$(jq -r '.id' "$HERE/cases.jsonl" | paste -sd, -)
JOBS=3

while [[ $# -gt 0 ]]; do
  case "$1" in
    --agents)   AGENTS="$2"; shift 2 ;;
    --models)   MODELS="$2"; shift 2 ;;
    --problems) PROBLEMS="$2"; shift 2 ;;
    --jobs)     JOBS="$2"; shift 2 ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
done

mkdir -p "$HERE/results"

CELLS=()
for a in $AGENTS; do
  for m in $MODELS; do
    for p in ${PROBLEMS//,/ }; do
      CELLS+=("$a|$m|$p")
    done
  done
done

LOG="$HERE/results/_run-$(date +%Y%m%d-%H%M%S).log"
echo "== ${#CELLS[@]} cells, $JOBS at a time, log $LOG"

running=0
for cell in "${CELLS[@]}"; do
  IFS='|' read -r a m p <<<"$cell"
  ( "$HERE/run.sh" "$a" "$m" "$p" 2>&1 | tail -1 >>"$LOG" ) &
  running=$((running + 1))
  if (( running >= JOBS )); then
    wait -n 2>/dev/null || wait
    running=$((running - 1))
  fi
done
wait

echo "== done, $(grep -c . "$LOG") cells finished"
cat "$LOG"
