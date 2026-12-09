#!/usr/bin/env bash
# Probe the platform webview for `hermit --app` and print the flags to build
# against it, or nothing at all when it cannot be found.
#
#   scripts/app_gui.sh cflags     -> -DCST_APP_GUI ... include flags
#   scripts/app_gui.sh libs       -> link flags (empty when unavailable)
#   scripts/app_gui.sh available  -> exit 0 when a window can be built
#
# The probe actually compiles and links a two-line program, because the
# failure this guards against is a header that exists without its library
# (webkit2gtk-4.1 vs 4.0, a missing pkg-config file) — which pkg-config alone
# reports as success.
#
# Windows: the WebView2 SDK is fetched by scripts/get_webview2.sh into
# third_party/webview2. Only the header is needed at build time: the loader
# (WebView2Loader.dll) is opened at run time with LoadLibrary, because the
# SDK's import library is an MSVC C++ object that MinGW cannot link.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WHAT="${1:-available}"
CC="${CC:-cc}"
# Clang-based cross builds (the NDK) only get the right target from
# CMAKE_C_COMPILER_TARGET; without it the probe compiles and links against the
# build machine's GTK and the real link then fails on aarch64.
CC_ARGS=()
[[ -n "${CC_TARGET:-}" ]] && CC_ARGS+=("--target=$CC_TARGET")

emit() { # emit <cflags> <libs>
  case "$WHAT" in
  cflags) printf '%s\n' "$1" ;;
  libs) printf '%s\n' "$2" ;;
  available) exit 0 ;;
  esac
  exit 0
}

unavailable() {
  case "$WHAT" in
  available) exit 1 ;;
  *) printf '\n' ;;
  esac
  exit 0
}

HOST="$("$CC" "${CC_ARGS[@]}" -dumpmachine 2>/dev/null || echo unknown)"
case "$HOST" in
*-mingw32* | *-windows*)
  WV2="$ROOT/third_party/webview2"
  [[ -f "$WV2/include/WebView2.h" ]] || unavailable
  # -isystem: the header is MIDL output for MSVC and warns on its own
  # __declspec(selectany) IIDs under -Werror. The DLL is not linked, so no -L.
  emit "-DCST_APP_GUI -isystem $WV2/include" \
    "-lole32 -loleaut32 -luser32 -lgdi32 -lshlwapi -lversion -luuid"
  ;;
esac

# GTK/WebKit probe. 4.1 is the GTK 3 ABI that ships today; 4.0 is the older
# one still found on long-term distros.
for pc in webkit2gtk-4.1 webkit2gtk-4.0; do
  pkg-config --exists gtk+-3.0 "$pc" 2>/dev/null || continue
  cf="$(pkg-config --cflags gtk+-3.0 "$pc")"
  lf="$(pkg-config --libs gtk+-3.0 "$pc")"
  tmp="$(mktemp -d "${TMPDIR:-/tmp}/hermit-app-probe-XXXXXX")"
  trap 'rm -rf "$tmp"' EXIT
  cat >"$tmp/probe.c" <<'C'
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>
int main(void) {
  if (!gtk_init_check(0, 0)) return 0;
  GtkWidget *v = webkit_web_view_new();
  return v ? 0 : 1;
}
C
  # shellcheck disable=SC2086
  # A system library whose own dependencies are temporarily inconsistent (a
  # distribution upgrading libjxl under webkit2gtk, say) still leaves the ABI
  # we need intact, so unresolved symbols inside a DSO do not fail the probe:
  # the window simply refuses to open until the system is consistent again.
  if "$CC" "${CC_ARGS[@]}" $cf -o "$tmp/probe" "$tmp/probe.c" $lf \
      -Wl,--allow-shlib-undefined >/dev/null 2>&1; then
    emit "-DCST_APP_GUI $cf" "$lf -Wl,--allow-shlib-undefined"
  fi
done

unavailable
