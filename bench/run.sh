#!/usr/bin/env bash
# Run one benchmark cell: one agent x one model x one problem.
#
#   bench/run.sh <agent> <model> <problem-id> [--keep]
#
#   agent  : hermit | codex | opencode
#   model  : a tokenhub model id, e.g. glm-5.3, kimi-k3.1-pro
#   problem: an id from bench/cases.jsonl, e.g. P01
#
# Every agent gets the same treatment: a fresh empty workspace, the identical
# prompt, the same wall-clock budget from cases.jsonl, and no network hints.
# gcc and python3 are the only tools promised by the environment.
#
# Results are appended as one JSON object to bench/results/<agent>-<model>.jsonl:
#   {agent, model, id, ok, answer, want, wall_s, exit, tokens, timed_out}
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
TOOLS="${BENCH_TOOLS:-$HOME/bench-tools}"
CASES="$HERE/cases.jsonl"
GOLD="$HERE/ref/gold.csv"
RESULTS="$HERE/results"

AGENT="${1:?usage: run.sh <agent> <model> <problem-id> [--keep]}"
MODEL="${2:?}"
PID="${3:?}"
KEEP="${4:-}"

[[ -f $CASES ]] || { echo "missing $CASES" >&2; exit 2; }
[[ -f $GOLD  ]] || { echo "missing $GOLD (run bench/ref/ref > bench/ref/gold.csv)" >&2; exit 2; }

CASE=$(jq -c --arg p "$PID" 'select(.id==$p)' "$CASES")
[[ -n $CASE ]] || { echo "unknown problem $PID" >&2; exit 2; }
PROMPT=$(jq -r '.prompt' <<<"$CASE")
LIMIT=$(jq -r '.timeout' <<<"$CASE")
ANSFILE=$(jq -r '.answer_file' <<<"$CASE")
WANT=$(awk -F, -v p="$PID" '$1==p{print $2}' "$GOLD")
[[ -n $WANT ]] || { echo "no gold answer for $PID" >&2; exit 2; }

BASE="${BENCH_WORK:-/tmp/bench}"
WORK="$BASE/$AGENT-$(echo "$MODEL" | tr '/' '_')-$PID"
rm -rf "$WORK"; mkdir -p "$WORK" "$RESULTS"

KEY=$(sed -n 's/^tokenhub.api_key=//p' "$HOME/.config/cst-agent/credentials")
[[ -n $KEY ]] || { echo "no tokenhub key in ~/.config/cst-agent/credentials" >&2; exit 2; }

# ---------------------------------------------------------------- per agent
case "$AGENT" in
hermit)
  # -H headless, -y no approvals, -n caps the model calls per turn.
  # METRICS is on by default but pinned to a known path inside the workspace
  # so tokens.py can find it without guessing at the config directory.
  export METRICS_PATH="$WORK/.metrics.jsonl"
  RUN=( "$ROOT/hermit" -P tokenhub -m "$MODEL" -M general -y -H -N -n 40
        -k "$KEY" -w "$WORK" )
  CMD=( "${RUN[@]}" -p "$PROMPT" )
  ;;
codex)
  # Codex 0.167 dropped wire_api=chat; tokenhub speaks /v1/responses, so the
  # provider is declared as responses.  bwrap is unavailable in this sandbox,
  # hence --dangerously-bypass-* (the outer harness is the isolation).
  CMD=( env TOKENHUB_API_KEY="$KEY" "$TOOLS/codex-x86_64-unknown-linux-musl" exec
        --skip-git-repo-check --ephemeral -C "$WORK"
        -m "$MODEL"
        -c model_provider=tokenhub
        -c 'model_providers.tokenhub.name=TokenHub'
        -c 'model_providers.tokenhub.base_url=https://tokenhub.tencentmaas.com/v1'
        -c 'model_providers.tokenhub.env_key=TOKENHUB_API_KEY'
        -c model_providers.tokenhub.wire_api=responses
        --dangerously-bypass-approvals-and-sandbox
        --json "$PROMPT" )
  ;;
opencode)
  cat > "$WORK/opencode.json" <<EOF
{
  "\$schema": "https://opencode.ai/config.json",
  "provider": {
    "tokenhub": {
      "npm": "@ai-sdk/openai-compatible",
      "name": "TokenHub",
      "options": { "baseURL": "https://tokenhub.tencentmaas.com/v1", "apiKey": "{env:TOKENHUB_API_KEY}" },
      "models": { "$MODEL": { "name": "$MODEL" } }
    }
  },
  "permission": { "edit": "allow", "bash": "allow", "webfetch": "allow" }
}
EOF
  CMD=( env TOKENHUB_API_KEY="$KEY" XDG_CONFIG_HOME="$WORK/.cfg"
        "$TOOLS/oc/opencode" run --auto --dir "$WORK"
        -m "tokenhub/$MODEL" --format json "$PROMPT" )
  ;;
*)
  echo "unknown agent: $AGENT" >&2; exit 2 ;;
esac

# ------------------------------------------------------------------- execute
T0=$(date +%s.%N)
( cd "$WORK" && timeout -k 5 "$LIMIT" "${CMD[@]}" ) >"$WORK/.stdout" 2>"$WORK/.stderr"
RC=$?
T1=$(date +%s.%N)
WALL=$(awk -v a="$T0" -v b="$T1" 'BEGIN{printf "%.2f", b-a}')
TIMED_OUT=0
[[ $RC -eq 124 || $RC -eq 137 ]] && TIMED_OUT=1

# ---------------------------------------------------------------- judge
ANS=""
[[ -f "$WORK/$ANSFILE" ]] && ANS=$(tr -d '[:space:]' < "$WORK/$ANSFILE" | head -c 64)
OK=0
if [[ -n $ANS && $ANS == "$WANT" ]]; then OK=1; fi

# TokenHub can burn the whole completion budget on reasoning and then report
# finish_reason=length with an empty body (see bench/TOKENHUB-AUDIT.md). That is
# an infrastructure fault, not a wrong answer; scoring it as "wrong" would read
# as "this agent is worse" when in fact nobody was given anything to work with.
VERDICT=wrong
if [[ $OK -eq 1 ]]; then
  VERDICT=pass
elif [[ $TIMED_OUT -eq 1 ]]; then
  VERDICT=timeout
elif grep -q '"finish_reason": *"length"' "$WORK/.stdout" 2>/dev/null &&
     ! grep -q '"content": *"[^"]' "$WORK/.stdout" 2>/dev/null; then
  VERDICT=gateway_fault
fi

# token usage, best effort per agent
# tokens.py knows all three formats; a null here means "not measured", and the
# scorer must report it as such rather than folding a 0 into an average.
TOKENS=$(python3 "$HERE/tokens.py" "$AGENT" "$WORK" 2>/dev/null)
[[ -n ${TOKENS:-} ]] || TOKENS=null

jq -nc --arg a "$AGENT" --arg m "$MODEL" --arg p "$PID" \
       --argjson ok "$OK" --arg ans "$ANS" --arg want "$WANT" \
       --argjson wall "$WALL" --argjson rc "$RC" --argjson to "$TOKENS" \
       --argjson tmo "$TIMED_OUT" --arg v "$VERDICT" \
  '{agent:$a, model:$m, id:$p, ok:($ok==1), answer:$ans, want:$want,
    wall_s:$wall, exit:$rc, tokens:$to, timed_out:($tmo==1), verdict:$v}' \
  >> "$RESULTS/$AGENT-$(echo "$MODEL" | tr '/' '_').jsonl"

printf '%-9s %-18s %-4s %-13s %7ss %s\n' "$AGENT" "$MODEL" "$PID" \
  "$(echo "${VERDICT^^}")" "$WALL" \
  "$([[ $OK -eq 1 ]] && echo "= $ANS" || echo "got ${ANS:-<none>} want $WANT")"

[[ $KEEP == --keep ]] || rm -rf "$WORK"
exit $((1 - OK))
