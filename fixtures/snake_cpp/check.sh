#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
make snake
test -x snake
