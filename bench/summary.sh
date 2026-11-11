#!/usr/bin/env bash
# Scoreboard over bench/results/*.jsonl.
#
#   bench/summary.sh            # per agent x model table
#   bench/summary.sh --detail   # plus one line per problem
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
R="$HERE/results"

shopt -s nullglob
FILES=("$R"/*.jsonl)
if (( ${#FILES[@]} == 0 )); then echo "no results in $R"; exit 1; fi

# A missing token count stays missing: it is excluded from the sum and the
# column shows how many cells actually reported one.
cat "${FILES[@]}" | jq -s '
  group_by([.agent, .model]) | map({
    agent:   .[0].agent,
    model:   .[0].model,
    n:       length,
    pass:    (map(select(.ok)) | length),
    wall:    (map(.wall_s) | add),
    wall_ok: (map(select(.ok) | .wall_s) | add // 0),
    tok:     (map(select(.tokens != null) | .tokens) | add // 0),
    tok_n:   (map(select(.tokens != null)) | length),
    tmo:     (map(select(.timed_out)) | length),
    gw:      (map(select(.verdict == "gateway_fault")) | length),
    wrong:   (map(select((.ok|not) and (.timed_out|not)
                         and (.verdict != "gateway_fault"))) | length)
  })
  | sort_by([-.pass, .wall_ok])
  | (["agent","model","pass","rate","wall_s","wall_ok_s","tok/cell","tok_n",
      "tmo","gw_fault","wrong"] | @tsv),
    (.[] | [ .agent, .model,
             "\(.pass)/\(.n)",
             "\((.pass * 100 / .n) | floor)%",
             (.wall | floor | tostring),
             (.wall_ok | floor | tostring),
             (if .tok_n > 0 then ((.tok / .tok_n) | floor | tostring) else "-" end),
             (.tok_n | tostring),
             (.tmo | tostring), (.gw | tostring), (.wrong | tostring) ] | @tsv)
' -r | column -t -s $'\t'

if [[ ${1:-} == --detail ]]; then
  echo
  echo "== per problem: P pass, . wrong, T timeout, G gateway fault (not scored)"
  cat "${FILES[@]}" | jq -s '
    (map(.id) | unique) as $ids
    | (group_by([.agent, .model])
       | map({key: "\(.[0].agent)/\(.[0].model)",
              value: (map({key: .id,
                           value: (if .ok then "P"
                                   elif .verdict == "gateway_fault" then "G"
                                   elif .timed_out then "T" else "." end)})
                      | from_entries)})
       | from_entries) as $m
    | (["cell"] + $ids | @tsv),
      ($m | to_entries[] as $e
          | ([$e.key] + [$ids[] as $i | ($e.value[$i] // "-")])
          | @tsv)
  ' -r | column -t -s $'\t'
fi
