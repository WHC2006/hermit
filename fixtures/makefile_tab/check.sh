#!/usr/bin/env bash
# Pass iff the agent wrote a working Makefile (recipes need real TABs).
set -euo pipefail
cd "$(dirname "$0")"
test -f Makefile
grep -q "$(printf '^\t')" Makefile
make clean >/dev/null
make test
make clean >/dev/null
test ! -e hello
