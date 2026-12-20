#!/usr/bin/env bash
# Install or update Hermit on Linux (x86_64, x86, aarch64) from a release.
#
#   curl -fsSL https://raw.githubusercontent.com/WHC2006/hermit/main/scripts/install_linux.sh | bash
#   scripts/install_linux.sh [--prefix DIR] [--version VER] [--no-update-helper]
#
# Downloads hermit-<ver>-linux-<arch>.tar.gz and its .sha256 from the GitHub
# release, verifies the checksum, and installs:
#
#   <prefix>/bin/hermit                       the static binary
#   <prefix>/bin/web/ui-next.{html,js,css}    UI Next disk assets (--web)
#   <prefix>/share/hermit/web/ui-next.*       same (FHS lookup)
#   <prefix>/bin/hermit-update                reruns this installer
#   <prefix>/share/hermit/hermit-icons.ttf    icon font
#   <prefix>/share/doc/hermit/{LICENSE,README.md,VERSION}
#
# <prefix> defaults to ~/.local (HERMIT_PREFIX overrides it). No compiler, no
# git, no checkout: this is the fast path for a machine that only wants the
# binary. Building from source instead: scripts/bootstrap_linux.sh --source.
#
# Env: HERMIT_PREFIX, HERMIT_VERSION (pin a release, default: latest),
# HERMIT_REPO (owner/name, default WHC2006/hermit), HERMIT_GITEA (a
# Gitea/Forgejo mirror to download from instead of GitHub).
#
# Requires: curl, tar, sha256sum (coreutils), and one of x86_64/x86/aarch64.
set -euo pipefail

PREFIX="${HERMIT_PREFIX:-$HOME/.local}"
VERSION="${HERMIT_VERSION:-}"
REPO="${HERMIT_REPO:-WHC2006/hermit}"
MIRROR="${HERMIT_GITEA:-}"
WRITE_UPDATE=1

while [[ $# -gt 0 ]]; do
  case "$1" in
  --prefix)
    PREFIX="${2:?--prefix needs a directory}"
    shift
    ;;
  --version)
    VERSION="${2:?--version needs a version}"
    shift
    ;;
  --no-update-helper) WRITE_UPDATE=0 ;;
  -h | --help)
    sed -n '2,22p' "$0"
    exit 0
    ;;
  *)
    echo "usage: $0 [--prefix DIR] [--version VER] [--no-update-helper]" >&2
    exit 2
    ;;
  esac
  shift
done
: "${PREFIX:=$HOME/.local}"
VERSION="${VERSION#v}"

die() {
  echo "error: $*" >&2
  exit 1
}

for tool in curl tar sha256sum; do
  command -v "$tool" >/dev/null 2>&1 || die "$tool is required"
done

case "$(uname -s)" in
Linux) ;;
Darwin)
  die "no prebuilt macOS binary yet; build it with scripts/bootstrap_linux.sh --source"
  ;;
*) die "this installer handles Linux; on $(uname -s) use scripts/bootstrap_linux.sh --source" ;;
esac

case "$(uname -m)" in
x86_64 | amd64) arch=x86_64 ;;
aarch64 | arm64) arch=aarch64 ;;
i686 | i386 | i586 | x86) arch=x86 ;;
*) die "no prebuilt binary for $(uname -m); build with scripts/bootstrap_linux.sh --source" ;;
esac

if [[ -n "$MIRROR" ]]; then
  api="${MIRROR%/}/api/v1/repos/$REPO/releases"
  base="${MIRROR%/}/$REPO/releases/download"
else
  api="https://api.github.com/repos/$REPO/releases"
  base="https://github.com/$REPO/releases/download"
fi

if [[ -z "$VERSION" ]]; then
  echo "==> latest release ($api/latest)"
  json="$(curl -fsSL --retry 2 --connect-timeout 15 "$api/latest")" ||
    die "cannot read $api/latest"
  tag="$(printf '%s\n' "$json" | sed -n 's/^[[:space:]]*"tag_name":[[:space:]]*"\([^"]*\)".*/\1/p' | head -1)"
  [[ -n "$tag" ]] || die "no tag_name in the reply from $api/latest"
  VERSION="${tag#v}"
fi
[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "not a release version: $VERSION"

name="hermit-$VERSION-linux-$arch.tar.gz"
url="$base/v$VERSION/$name"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/hermit-install.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT

echo "==> download $url"
curl -fSL --retry 2 --connect-timeout 15 --progress-bar -o "$tmp/$name" "$url" ||
  die "download failed: $url"

# The sidecar is published with every asset; a missing one means the release
# is incomplete, not that the check can be skipped.
if curl -fsSL --retry 2 -o "$tmp/$name.sha256" "$url.sha256"; then
  (cd "$tmp" && sha256sum -c "$name.sha256" >/dev/null) ||
    die "sha256 mismatch for $name"
  echo "    sha256 ok"
else
  die "no checksum published for $name"
fi

tar -C "$tmp" -xzf "$tmp/$name"
src="$tmp/hermit-$VERSION-linux-$arch"
[[ -x "$src/hermit" ]] || die "$name has no hermit binary"

mkdir -p "$PREFIX/bin" "$PREFIX/share/hermit" "$PREFIX/share/doc/hermit"
# A running binary cannot be replaced in place, but it can be replaced by
# rename: install next to it, then move.
install -m 0755 "$src/hermit" "$PREFIX/bin/hermit.new"
mv -f "$PREFIX/bin/hermit.new" "$PREFIX/bin/hermit"
for doc in LICENSE README.md VERSION; do
  [[ -f "$src/$doc" ]] && install -m 0644 "$src/$doc" "$PREFIX/share/doc/hermit/$doc"
done
font="$src/share/hermit/hermit-icons.ttf"
[[ -f "$font" ]] || font="$src/hermit-icons.ttf"
if [[ -f "$font" ]]; then
  install -m 0644 "$font" "$PREFIX/share/hermit/hermit-icons.ttf"
fi

# UI Next JS/CSS are not embedded in the binary; --web serves them from disk
# next to hermit (…/bin/web) or under share/hermit/web. Skipping this left
# 1.4.5 installs on a white screen after hermit-update via this script.
web_src=""
if [[ -f "$src/web/ui-next.js" && -f "$src/web/ui-next.css" ]]; then
  web_src="$src/web"
elif [[ -f "$src/share/hermit/web/ui-next.js" && -f "$src/share/hermit/web/ui-next.css" ]]; then
  web_src="$src/share/hermit/web"
fi
if [[ -n "$web_src" ]]; then
  mkdir -p "$PREFIX/bin/web" "$PREFIX/share/hermit/web"
  for f in ui-next.html ui-next.js ui-next.css hermit-native-bridge.js; do
    [[ -f "$web_src/$f" ]] || continue
    install -m 0644 "$web_src/$f" "$PREFIX/bin/web/$f"
    install -m 0644 "$web_src/$f" "$PREFIX/share/hermit/web/$f"
  done
  echo "    UI Next assets -> $PREFIX/bin/web + share/hermit/web"
else
  echo "warning: tarball missing web/ui-next.{js,css}; hermit --web will white-screen" >&2
fi

if ((WRITE_UPDATE)); then
  # The helper fetches this same script again, so an update is one command.
  updater="https://raw.githubusercontent.com/$REPO/main/scripts/install_linux.sh"
  cat >"$PREFIX/bin/hermit-update" <<EOF
#!/bin/sh
# Update Hermit in $PREFIX from the latest release.
exec curl -fsSL "$updater" | bash -s -- --prefix "$PREFIX" "\$@"
EOF
  chmod 0755 "$PREFIX/bin/hermit-update"
fi

echo
echo "OK: $("$PREFIX/bin/hermit" --version) installed in $PREFIX/bin"
case ":$PATH:" in
*":$PREFIX/bin:"*) ;;
*) echo "Add it to PATH: export PATH=\"$PREFIX/bin:\$PATH\"" ;;
esac
echo "Update later with: hermit-update"
