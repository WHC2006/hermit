#!/usr/bin/env bash
# Build a patched liblazybox archive that hermit can statically link.
#
#   scripts/build_lazybox_embed.sh host
#   scripts/build_lazybox_embed.sh linux-x86_64|linux-x86|linux-aarch64
#   scripts/build_lazybox_embed.sh mingw
#   scripts/build_lazybox_embed.sh android-arm64-v8a|android-x86_64
#
# Checks out LAZYBOX_REV (default: current upstream main), applies
# third_party/lazybox/0001-Expose-embed-dispatch-API-for-single-file-hosts.patch
# when lb_dispatch_main is missing, then writes:
#   third_party/lazybox-lib/<target>/liblazybox*.a
# Host builds also refresh third_party/lazybox-src/liblazybox.a so a bare
# `make hermit` auto-enables CST_EMBED_LAZYBOX.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TP="$ROOT/third_party"
SRC="$TP/lazybox-src"
PATCH="$TP/lazybox/0001-Expose-embed-dispatch-API-for-single-file-hosts.patch"
TARGET="${1:?usage: $0 host|linux-ARCH|mingw|android-ABI}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
# Pin to the tree the embed patch applies cleanly to. Bump together with
# scripts/build_third_party_mingw.sh when upstream moves.
LAZYBOX_REV="${LAZYBOX_REV:-6eb200b996eee27af1feff9c31db123e73932dbb}"

need() { command -v "$1" >/dev/null || { echo "missing: $1" >&2; exit 1; }; }
need git
need make
need patch

github_clone_urls() {
  local url="$1" path
  path="${url#https://github.com/}"
  path="${path%.git}"
  # GitHub first: this repo and CI both live there. Mirrors are only a
  # fallback for local networks that cannot reach github.com.
  printf '%s\n' \
    "https://github.com/${path}.git" \
    "https://ghfast.top/https://github.com/${path}.git" \
    "https://ghproxy.net/https://github.com/${path}.git" \
    "https://gitclone.com/github.com/${path}.git"
}

checkout_lazybox() {
  local url="https://github.com/WHC2006/lazybox.git" m ok=0
  if [[ ! -d "$SRC/.git" ]]; then
    while IFS= read -r m; do
      echo "  clone $m"
      rm -rf "$SRC"
      if git clone -q --filter=blob:none "$m" "$SRC"; then
        ok=1
        break
      fi
    done < <(github_clone_urls "$url")
    [[ $ok -eq 1 ]] || { echo "clone failed: $url" >&2; exit 1; }
  fi
  if ! git -C "$SRC" rev-parse -q --verify "$LAZYBOX_REV^{commit}" >/dev/null; then
    git -C "$SRC" fetch -q --tags origin || true
    git -C "$SRC" fetch -q origin main || true
    git -C "$SRC" fetch -q origin "$LAZYBOX_REV" || true
  fi
  git -C "$SRC" checkout -q --detach "$LAZYBOX_REV"
  git -C "$SRC" reset -q --hard "$LAZYBOX_REV"
  git -C "$SRC" clean -qfd
}

apply_embed_patch() {
  if grep -q 'lb_dispatch_main' "$SRC/include/lazybox.h" &&
     grep -q 'clone_one_stmt' "$SRC/src/shell/exec.c"; then
    echo "  lazybox already exports lb_dispatch_main"
    return 0
  fi
  [[ -f "$PATCH" ]] || { echo "missing $PATCH" >&2; exit 1; }
  echo "  apply embed dispatch patch"
  git -C "$SRC" apply --whitespace=nowarn "$PATCH"
  grep -q 'lb_dispatch_main' "$SRC/include/lazybox.h" || {
    echo "patch applied but lb_dispatch_main is still missing" >&2
    exit 1
  }
  grep -q 'clone_one_stmt' "$SRC/src/shell/exec.c" || {
    echo "patch applied but background-job AST clone is still missing" >&2
    exit 1
  }
}

install_license() {
  mkdir -p "$TP/lazybox"
  if [[ -f "$SRC/LICENSE" ]]; then
    cp -f "$SRC/LICENSE" "$TP/lazybox/LICENSE.lazybox"
  fi
}

checkout_lazybox
apply_embed_patch
install_license

out=""
case "$TARGET" in
host)
  need "${CC:-gcc}"
  make -C "$SRC" clean >/dev/null 2>&1 || true
  make -C "$SRC" -j"$JOBS" PROFILE=full liblazybox.a
  out="$TP/lazybox-lib/host"
  mkdir -p "$out"
  cp -f "$SRC/liblazybox.a" "$out/liblazybox.a"
  echo "$out/liblazybox.a"
  ;;
linux-x86_64 | linux-x86 | linux-aarch64)
  arch="${TARGET#linux-}"
  if [[ -z "${LINUX_HOST:-}" ]] || ! command -v "$LINUX_HOST-gcc" >/dev/null; then
    read -r LINUX_HOST bindir < <(bash "$ROOT/scripts/ci_linux_toolchain.sh" "$arch")
    export PATH="$bindir:$PATH"
  fi
  need "$LINUX_HOST-gcc"
  need "$LINUX_HOST-ar"
  make -C "$SRC" clean >/dev/null 2>&1 || true
  make -C "$SRC" -j"$JOBS" PROFILE=full liblazybox.a \
    CC="$LINUX_HOST-gcc" AR="$LINUX_HOST-ar"
  out="$TP/lazybox-lib/$TARGET"
  mkdir -p "$out"
  cp -f "$SRC/liblazybox.a" "$out/liblazybox.a"
  # Do not leave a musl archive where a host `make hermit` would pick it up.
  if [[ -f "$TP/lazybox-lib/host/liblazybox.a" ]]; then
    cp -f "$TP/lazybox-lib/host/liblazybox.a" "$SRC/liblazybox.a"
  else
    rm -f "$SRC/liblazybox.a"
  fi
  echo "$out/liblazybox.a"
  ;;
mingw)
  H="${MINGW_HOST:-x86_64-w64-mingw32}"
  T="${H:+$H-}"
  need "${T}gcc"
  need "${T}ar"
  make -C "$SRC" clean >/dev/null 2>&1 || true
  make -C "$SRC" -j"$JOBS" PROFILE=full windows \
    WIN_CC="${T}gcc" WIN_AR="${T}ar"
  out="$TP/lazybox-lib/mingw"
  mkdir -p "$out" "$TP/lazybox"
  cp -f "$SRC/liblazybox-win.a" "$out/liblazybox-win.a"
  cp -f "$SRC/lazybox.exe" "$TP/lazybox/lazybox.exe"
  echo "$out/liblazybox-win.a"
  ;;
android-arm64-v8a | android-x86_64)
  abi="${TARGET#android-}"
  NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}"
  [[ -n "$NDK" && -d "$NDK" ]] || {
    echo "set ANDROID_NDK_HOME to build $TARGET" >&2
    exit 1
  }
  prebuilt="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
  [[ -d "$prebuilt/bin" ]] || prebuilt="$(echo "$NDK"/toolchains/llvm/prebuilt/* | awk '{print $1}')"
  case "$abi" in
  arm64-v8a) triple=aarch64-linux-android24 ;;
  x86_64) triple=x86_64-linux-android24 ;;
  esac
  need "$prebuilt/bin/${triple}-clang"
  need "$prebuilt/bin/llvm-ar"
  make -C "$SRC" clean >/dev/null 2>&1 || true
  # libhermit.so is a shared object, so the archive must be PIC.
  make -C "$SRC" -j"$JOBS" PROFILE=full liblazybox-android.a \
    ANDROID_CC="$prebuilt/bin/${triple}-clang" ANDROID_AR="$prebuilt/bin/llvm-ar" \
    CFLAGS="-std=c11 -Wall -Wextra -O2 -g -fPIC"
  out="$TP/lazybox-lib/$TARGET"
  mkdir -p "$out"
  cp -f "$SRC/liblazybox-android.a" "$out/liblazybox-android.a"
  echo "$out/liblazybox-android.a"
  ;;
*)
  echo "unknown target: $TARGET" >&2
  exit 2
  ;;
esac
