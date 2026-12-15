#!/usr/bin/env bash
# CI helper: apt-get install with retries.
#
#   scripts/ci_apt.sh PKG [PKG...]
#
# A runner's package mirror hiccup (apt exit 100: "Some archives failed to
# download" / hash mismatch / empty indexes → "Unable to locate package")
# fails a build that has nothing to do with the package. Three attempts with
# `Acquire::Retries` and a list wipe in between, then give up. Runs without
# sudo when it is already root (the container jobs).
set -uo pipefail
pkgs=("$@")
if [[ ${#pkgs[@]} -eq 0 ]]; then
  echo "usage: $0 PKG [PKG...]" >&2
  exit 2
fi

SUDO=""
if [[ "$(id -u)" -ne 0 ]]; then
  command -v sudo >/dev/null 2>&1 || {
    echo "not root and no sudo" >&2
    exit 1
  }
  SUDO="sudo"
fi

run() { $SUDO apt-get -o Acquire::Retries=5 "$@"; }

for try in 1 2 3; do
  # Quiet on the first pass; show update noise on retries so a broken mirror
  # is visible in the log instead of only "Unable to locate package".
  if [[ "$try" -eq 1 ]]; then
    upd_flags=(-qq)
  else
    upd_flags=()
    $SUDO rm -rf /var/lib/apt/lists/*
  fi
  if run update "${upd_flags[@]}" &&
    run install -y -qq --no-install-recommends -o Dpkg::Options::=--force-confold \
      "${pkgs[@]}"; then
    exit 0
  fi
  echo "apt-get failed (attempt $try/3); retrying" >&2
  sleep $((try * 10))
done

echo "apt-get install failed after 3 attempts: ${pkgs[*]}" >&2
exit 1
