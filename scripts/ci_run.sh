#!/usr/bin/env bash
# Run a build command in CI, keep its output, and republish the first error
# lines as ::error:: annotations.
#
# GitHub's job-log endpoint requires admin rights on the repository, so a
# failure inside a packaging script is otherwise invisible from outside the
# Actions UI. Annotations ride on the check run, which is public.
#
#   scripts/ci_run.sh bash scripts/package_linux.sh x86_64
set -uo pipefail

[[ $# -gt 0 ]] || { echo "usage: $0 COMMAND..." >&2; exit 2; }

log="$(mktemp "${TMPDIR:-/tmp}/ci-run-XXXXXX.log")"
trap 'rm -f "$log"' EXIT
"$@" 2>&1 | tee "$log"
rc=$?
if [[ "$rc" -ne 0 ]]; then
  echo "--- $* failed with $rc; first errors:"
  grep -h -m8 -E "error:|Error [0-9]|CMake Error|FAILED|undefined reference|No such file|cannot find|not found" "$log" |
    sed 's/^/::error::/' || true
  # Scripts that fail without an "error:" line (cmake, configure) still need
  # something readable: annotate the tail as well.
  tail -8 "$log" | cut -c1-300 | sed 's/^/::error::tail: /' || true
  echo "--- last 40 lines"
  tail -40 "$log"
  exit "$rc"
fi
