# Hermit-MathBench: protocol, findings, and what it does not measure

Status: **partially run**. The harness, the reference answers and the judging
are verified; the full 3 x 3 x 23 matrix has not been run. Numbers that follow
are real measurements, marked with their sample size.

See `TOKENHUB-AUDIT.md` in this directory: the P23 column is **void**, because
the gateway returns a reasoning-only response with no content, and the harness
now records `verdict:"gateway_fault"` so an infrastructure fault can never be
scored as a wrong answer.

## 1. What the benchmark is

23 problems, every answer a single integer, every answer cross-checked by two
independently written solvers.

* `bench/cases.jsonl` — the problems (prompt, timeout, answer file).
* `bench/ref/ref.c` — fast reference solver for P01–P22 (38 s for all 22).
* `bench/ref/ring.c` — reference for P23 (1.06 s).
* `bench/ref/brute.py` — second opinion: `agree` re-solves each problem naively
  at reduced scale; `cert` checks the full-scale answer with a structurally
  different algorithm.
* `bench/run.sh` — one cell: agent x model x problem.
* `bench/matrix.sh` — the grid; `bench/summary.sh` — the scoreboard.
* `bench/tokens.py` — normalises three different usage formats.

The judging rule is deliberately stupid: read one file, compare one integer.
No fuzzy matching, no LLM-as-judge.

## 2. The reference answers, and the bugs the cross-check caught

Three real bugs in my own reference code, each caught by the second solver:

| Problem | Symptom | Cause | Fix |
|---|---|---|---|
| P08 discrete log | returned `2^64-1` | `bsearch` compared the `j` tie-break field, so a probe key with `j=0` never matched | split out a value-only comparator; answer 230659825 confirmed by 190M-step brute force |
| P15 integral | disagreed with Python by 1e-2 | 7-point Gauss–Kronrod nodes used as if 15-point | switched the check to Romberg; both agree on 0.662700956 → 662700956 |
| P16 best approximation | returned 1542841 with q ≤ 10^6 | semiconvergent denominators were not bounded by Q | enumerate all semiconvergents, compare with `__int128`; answer 978122, confirmed by exhaustive q ≤ 10^6 |

This is the whole reason the benchmark has two solvers per problem. Had
`ref.c` been trusted alone, P08, P15 and P16 would have failed every agent.

P23 was verified three ways that share no code: packed-bitset C (1.06 s),
inclusion–exclusion over the six odd-count divisors, and a plain Python
`bytearray` flip (49.8 s). All give S ≡ 196431735 (mod 10^9+7).

## 3. The P23 finding: a gateway bug, not an agent result

P23 is the "parity-inverting ring" problem. The harness recorded:

| agent | reported |
|---|---|
| codex | PASS 196431735 (150.0 s) |
| hermit | fail, no answer.txt (150.0 s) |
| opencode | fail, no answer.txt (150.0 s) |

That table is **not an agent comparison**. It is a TokenHub defect. Driven
directly with curl, isolate it:

| request | result |
|---|---|
| short prompt, `/chat/completions`, `stream:false` | 200 in 5.0 s |
| P23 prompt, `stream:false`, **no `max_tokens`** | **0 bytes in 300 s** |
| P23 prompt, `stream:false`, `max_tokens: 500` | 200 in 18.6 s, 2078 bytes |
| P23 prompt, `stream:false`, `max_tokens: 1000` | 200 in 34.2 s, 3746 bytes |
| P23 prompt, `stream:false`, `max_tokens: 2000` | 200 in 72.9 s, 6891 bytes |
| P23 prompt, `stream:true` | 200, first byte 4.4 s, 736 chunks, **0 characters of content**, `finish_reason: length` |
| P23 prompt, `stream:true, reasoning_effort:"medium"` | 200, first byte 1.8 s, 1167 chunks, 8292 chars of reasoning, **0 characters of content** |
| P23 prompt, `stream:false`, three different models (glm-5.3, deepseek-flash, kimi-k3.1-pro) | 0 bytes in 90–300 s each |

Two distinct faults, and the boundary between them is `max_tokens`:

* **Without `max_tokens`, the non-streaming path never returns.** No status
  code, no error body, connection held. Supplying any `max_tokens` makes the
  same request answer in 18–73 s, so the upstream is healthy and the defect is
  in the default path: it applies neither a default cap nor a read timeout.
* **With `max_tokens`, the body comes back empty.** The model spends the whole
  completion budget on reasoning (`reasoning_tokens == completion_tokens ==
  max_tokens`) and emits no content, while reporting
  `finish_reason:"length"` on an HTTP 200.

`bench/TOKENHUB-AUDIT.md` has the full matrix and grades the two faults
separately: the first has no defensible reading, the second is permitted by the
OpenAI spec and needs a notice field rather than a protocol fix.

Hermit is not at fault and cannot work around it: it streams (so it has
`ttfb` 1.8 s), but with zero content chunks and no `finish_reason` there is
nothing to feed the agent loop, and its 60-second stall guard never trips
because reasoning tokens keep arriving. It sat for 400 s with a 0-byte metrics
file.

Codex "passing" is not superior reasoning. Codex goes through `/v1/responses`,
a different endpoint with a different budget path, and 150.01 s was the
harness timeout — it wrote `answer.txt` with the right integer, but the
wall-clock number is meaningless because the process was killed at the limit.

**Conclusion: P23 must not be scored until TokenHub's reasoning-only
non-streaming behaviour is fixed or worked around (set an explicit
`max_tokens`, or fail fast when a stream ends with no content).** Codex's
"pass" and Hermit's "fail" here are an artefact.

## 4. The P19 measurement (n = 1, honest sample size)

One problem, one model (glm-5.3), three agents, all correct:

| agent | wall | tokens |
|---|---|---|
| hermit | 50.9 s | 36,114 |
| codex | 62.7 s | 33,632 |
| opencode | 64.0 s | 26,814 |

All three solved it; the spread is 1 : 1.23 : 1.26 in time. With n = 1 this
says nothing about the architectures. It does show the harness works
end-to-end for all three.

Note the direction of the token numbers: Hermit is the **most** expensive, not
the cheapest. Its system prompt is ~5.5 KB. If that holds over 23 problems it
is a real cost of the math-mode contract, and the report should say so rather
than bury it.

## 5. Token measurement: fixed, previously garbage

Earlier numbers (155 and 64) were regex noise. The three formats:

| agent | where the count lives |
|---|---|
| hermit | `.agent/metrics/*.jsonl`, records with `type:"step"`, sum `prompt_tokens + completion_tokens` |
| codex | stdout JSONL, `turn.completed.usage.{input_tokens,output_tokens}` |
| opencode | stdout JSONL, `step_finish.part.tokens.total` |

Definition used for all three: sum over model calls of prompt + completion,
with prompt including cache hits. A cached prompt token still occupies the
window; counting only misses would flatter whichever agent caches hardest.
`tokens.py` prints nothing when it cannot parse, and the summary keeps nulls
out of the average instead of folding them in as zero.

## 6. Environment

Identical for every agent: gcc 16.2.1, python3 3.15.0, no network hints, no
preinstalled maths libraries. cmake, nix and ninja are absent; node is absent,
so opencode runs from its bundled glibc build.

| agent | version | entry point |
|---|---|---|
| hermit | 1.1.1 | `-P tokenhub -m MODEL -M general -y -H -N -n 40` |
| codex | 0.167.1 | `exec --ephemeral -c model_provider=tokenhub -c wire_api=responses` |
| opencode | 1.19.5 | `run --auto -m tokenhub/MODEL --format json` |

Codex 0.167 dropped `wire_api=chat` entirely; tokenhub's `/v1/responses` makes
it work. Codex also needs `--dangerously-bypass-approvals-and-sandbox` because
bwrap is unavailable here — the outer harness is the isolation, for all three
agents equally.

## 7. What this benchmark still does not measure

* **Tool Reliance.** Not implemented. Counting kernel calls versus compiles
  versus verify-triggered retries needs a parser per agent's session format.
  Until that exists, any claim that Hermit "relies on symbolic verification
  rather than guessing" is unmeasured.
* **Statistical power.** One run per cell, 23 problems. One problem flipping is
  4.3 percentage points. Do not read a 2-problem gap as a ranking.
* **The full matrix.** 3 agents x 3 models x 23 problems = 207 cells, roughly
  3–5 hours. Only the glm-5.3 column has been touched, and only partially.

## 8. Two problems with the premise worth stating plainly

**P23 is not hard for the reasons claimed.** The prompt asserted that Python
would OOM or TLE on `N = 10^9` and that only symbolic symmetry-breaking could
crack it. Measured: a plain `bytearray(N)` flip finishes in **49.8 s** and
needs 1 GB. That is within any 120–150 s budget. The recurrence produces only
**503** distinct step values, but after folding to odd multiplicity only **6**
divisors remain: {2, 3, 8, 5008, 7503, 8752}. That makes it a modest
inclusion–exclusion exercise, not a "one question decides everything" test.

**Bigger N would not fix it.** Raising N until Python times out would also
raise the reference cost and the memory floor for everyone; the discrimination
would come from RAM, not from reasoning. A better discriminator is to require
the closed-form answer for several N in one run, so a brute-force submission
cannot finish and a derived one can.

## 9. Reproducing

```bash
cd bench/ref && gcc -O2 -o ref ref.c -lm && gcc -O2 -o ring ring.c
./ref > gold.csv                       # 38 s, all of P01–P22
./ring 1000000000 200000               # 1.06 s, P23
python3 brute.py agree                 # naive cross-check, ~2 min
python3 brute.py cert                  # full-scale certificates
cd .. && bash matrix.sh --models glm-5.3 --jobs 6
bash summary.sh --detail
```
