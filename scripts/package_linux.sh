#!/usr/bin/env bash
# Static musl build of hermit for one architecture, packed as
# dist/hermit-VERSION-linux-ARCH.tar.gz (+ .sha256).
#   scripts/package_linux.sh x86_64|x86|aarch64
# CST_LINUX_CHECK=1 also runs `make check` (only where the binaries can run).
# CST_FORCE_REBUILD=1 forces a clean tree; otherwise same compiler+version
# reuses object files (much faster CI/local repacks).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib_release.sh
. "$ROOT/scripts/lib_release.sh"
ARCH="${1:?usage: $0 x86_64|x86|aarch64}"
PREFIX="$ROOT/third_party/prefix-linux-$ARCH"
cd "$ROOT"

read -r LINUX_HOST bindir < <(bash scripts/ci_linux_toolchain.sh "$ARCH")
export PATH="$bindir:$PATH" LINUX_HOST
T="$LINUX_HOST-"

if [[ ! -f "$PREFIX/lib/libcurl.a" || ! -f "$PREFIX/lib/libncursesw.a" ]]; then
  bash scripts/build_third_party_linux.sh "$ARCH"
fi

# Static musl liblazybox: release tarballs ship a single-file hermit.
bash scripts/build_lazybox_embed.sh "linux-$ARCH"
LAZYBOX_LIB="$ROOT/third_party/lazybox-lib/linux-$ARCH/liblazybox.a"
[[ -f "$LAZYBOX_LIB" ]] || { echo "missing $LAZYBOX_LIB" >&2; exit 1; }

# Only the static prefix: no host .pc file may leak into the link.
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"
unset PKG_CONFIG_PATH CC CFLAGS LDFLAGS
mk=(make CC="${T}gcc" AR="${T}ar" STATIC=1
  CFLAGS="-std=c11 -Wall -Wextra -O2 -g -Werror"
  CST_EMBED_LAZYBOX=1 LAZYBOX_LIB="$LAZYBOX_LIB")

stamp=".gen/release-linux-$ARCH.stamp"
want="$(cst_build_stamp "${T}gcc") $(sha256sum "$LAZYBOX_LIB" | awk '{print $1}')"
if [[ "${CST_FORCE_REBUILD:-0}" == 1 || ! -f hermit || ! -f "$stamp" ||
  "$(cat "$stamp" 2>/dev/null || true)" != "$want" ]]; then
  echo "==> clean rebuild ($ARCH)"
  make clean >/dev/null
  make -C vendor/sashidown clean >/dev/null 2>&1 || true
else
  echo "==> incremental rebuild ($ARCH, stamp match)"
fi
"${mk[@]}" -j"$(nproc)" hermit
mkdir -p .gen
printf '%s\n' "$want" >"$stamp"

if "${T}readelf" -l hermit | grep -q 'Requesting program interpreter'; then
  echo "hermit is dynamically linked" >&2
  exit 1
fi
if [[ "${CST_LINUX_CHECK:-0}" == 1 ]]; then
  "${mk[@]}" check
fi

ver="$(cst_version)"
name="hermit-$ver-linux-$ARCH"
rel="dist/$name"
rm -rf "$rel"
mkdir -p "$rel"
cp -f hermit "$rel/hermit"
"${T}strip" "$rel/hermit"
cp -f README.md "$rel/README.md"
cp -f LICENSE "$rel/LICENSE"
[[ -f third_party/lazybox/LICENSE.lazybox ]] &&
  cp -f third_party/lazybox/LICENSE.lazybox "$rel/LICENSE.lazybox"
echo "$ver" >"$rel/VERSION"
# Ship icon font + animation frames with the release tarball.
if [[ ! -f res/hermit-icons.ttf ]]; then
  python3 scripts/build_hermit_font.py >/dev/null 2>&1 || true
fi
if [[ -f res/hermit-icons.ttf ]]; then
  mkdir -p "$rel/share/hermit" "$rel/share/fonts/hermit"
  cp -f res/hermit-icons.ttf "$rel/hermit-icons.ttf"
  cp -f res/hermit-icons.ttf "$rel/share/hermit/hermit-icons.ttf"
  cp -f res/hermit-icons.ttf "$rel/share/fonts/hermit/hermit-icons.ttf"
fi
if [[ -d res/hermit-frames ]]; then
  mkdir -p "$rel/share/hermit/frames"
  cp -a res/hermit-frames/. "$rel/share/hermit/frames/"
fi
# UI Next JS/CSS are too large to embed; ship next to the binary and under
# share/hermit/web so --web /ui-next works after install (see wui_ui_next_disk).
if [[ -f web/ui-next.js && -f web/ui-next.css ]]; then
  mkdir -p "$rel/web" "$rel/share/hermit/web"
  cp -f web/ui-next.html web/ui-next.js web/ui-next.css "$rel/web/"
  cp -f web/ui-next.html web/ui-next.js web/ui-next.css "$rel/share/hermit/web/"
  if [[ -f web/hermit-native-bridge.js ]]; then
    cp -f web/hermit-native-bridge.js "$rel/web/"
    cp -f web/hermit-native-bridge.js "$rel/share/hermit/web/"
  fi
else
  echo "warning: web/ui-next.{js,css} missing; /ui-next will white-screen" >&2
fi
tgz="$(cst_pack_tgz dist "$name")"
ls -la "$rel"
echo "$ROOT/$tgz"
