#!/usr/bin/env bash
# Pass iff the task is done (used by scripts/e2e_fixture.sh).
set -euo pipefail
cd "$(dirname "$0")"
make test
