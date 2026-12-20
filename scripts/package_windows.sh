#!/usr/bin/env bash
# Assemble dist/windows-x86_64/ and dist/hermit-VERSION-windows-x86_64.zip
# from the cross build (build-win-tui, else build-win; CST_WIN_BUILD=DIR
# picks another, e.g. build-msys2). lazybox.exe is optional when hermit was
# built with CST_HAS_LAZYBOX (single-file embed); kept as a sidecar fallback.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib_release.sh
. "$ROOT/scripts/lib_release.sh"
REL="$ROOT/dist/windows-x86_64"
if [[ -n "${CST_WIN_BUILD:-}" ]]; then
  EXE="$ROOT/$CST_WIN_BUILD/hermit.exe"
  [[ -f "$EXE" ]] || EXE="$ROOT/$CST_WIN_BUILD/cst-agent.exe"
else
  EXE="$ROOT/build-win-tui/hermit.exe"
  [[ -f "$EXE" ]] || EXE="$ROOT/build-win-tui/cst-agent.exe"
  [[ -f "$EXE" ]] || EXE="$ROOT/build-win/hermit.exe"
  [[ -f "$EXE" ]] || EXE="$ROOT/build-win/cst-agent.exe"
fi
LX="$ROOT/third_party/lazybox/lazybox.exe"
[[ -f "$EXE" ]] || { echo "no hermit.exe; build first" >&2; exit 1; }

ver="$(cst_version)"
strip="${MINGW_HOST-x86_64-w64-mingw32}"
strip="${strip:+$strip-}strip"
command -v "$strip" >/dev/null || strip=strip # MSYS2: unprefixed

rm -rf "$REL"
mkdir -p "$REL"
cp -f "$EXE" "$REL/hermit.exe"
"$strip" "$REL/hermit.exe"
# `hermit --app` opens WebView2Loader.dll at run time (see src/app_window.c);
# the runtime itself is Edge, already on the machine.
cp -f "$ROOT/third_party/webview2/x64/WebView2Loader.dll" "$REL/"
cp -f "$ROOT/third_party/webview2/LICENSE.txt" "$REL/LICENSE.WebView2.txt"
if [[ -f "$LX" ]]; then
  cp -f "$LX" "$REL/lazybox.exe"
  cp -f "$ROOT/third_party/lazybox/LICENSE.lazybox" "$REL/"
else
  echo "note: no sidecar lazybox.exe (expect CST_HAS_LAZYBOX embed in hermit.exe)" >&2
  cp -f "$ROOT/third_party/lazybox/LICENSE.lazybox" "$REL/" 2>/dev/null || true
fi
cp -f "$ROOT/docs/README-windows.md" "$REL/README.md"
cp -f "$ROOT/LICENSE" "$REL/LICENSE.txt"
cp -f "$ROOT/scripts/windows/hermit-update.cmd" "$ROOT/scripts/install_windows.ps1" "$REL/"
echo "$ver" >"$REL/VERSION"
# UI Next disk bundles (not embedded); required for /ui-next after install.
if [[ -f "$ROOT/web/ui-next.js" && -f "$ROOT/web/ui-next.css" ]]; then
  mkdir -p "$REL/web"
  cp -f "$ROOT/web/ui-next.html" "$ROOT/web/ui-next.js" "$ROOT/web/ui-next.css" "$REL/web/"
  [[ -f "$ROOT/web/hermit-native-bridge.js" ]] &&
    cp -f "$ROOT/web/hermit-native-bridge.js" "$REL/web/"
else
  echo "warning: web/ui-next.{js,css} missing; /ui-next will white-screen" >&2
fi

zip="$ROOT/dist/hermit-$ver-windows-x86_64.zip"
rm -f "$zip"
(cd "$ROOT/dist" && zip -qr "$zip" windows-x86_64)
cst_sha256_write "$zip"
ls -la "$REL"
echo "$zip"

# NSIS installer from the same folder (CST_REQUIRE_NSIS=1: fail without makensis).
setup="$ROOT/dist/hermit-$ver-windows-x86_64-setup.exe"
if command -v makensis >/dev/null; then
  rm -f "$setup"
  makensis -V2 -WX -INPUTCHARSET UTF8 -DVERSION="$ver" -DSRCDIR="$REL" \
    -DOUTFILE="$setup" "$ROOT/scripts/windows/hermit.nsi"
  cst_sha256_write "$setup"
  echo "$setup"
elif [[ "${CST_REQUIRE_NSIS:-0}" == 1 ]]; then
  echo "makensis not found" >&2
  exit 1
else
  echo "makensis not found; skipping the installer" >&2
fi
