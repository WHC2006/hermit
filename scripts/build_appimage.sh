#!/bin/sh
# Build a Linux AppImage for hermit.
#
#   scripts/build_appimage.sh [output-dir]
#
# An AppImage is a squashfs image with a runtime prepended: the user
# downloads one file, chmod +x, and runs it. No install, no root.
#
# Two binaries, because `hermit --app` needs a toolkit a static binary cannot
# have:
#
#   usr/bin/hermit-app   glibc build linked against the system WebKitGTK 2:
#                        opens the window. Found first by AppRun when both the
#                        binary and libwebkit2gtk-4.1 are present.
#   usr/bin/hermit       the static musl build: no dependencies at all, so the
#                        AppImage still starts (as --web / TUI) on a machine
#                        without the GTK development stack's runtime libs.
#
# AppRun picks one at startup. The window is not bundled: WebKitGTK is a
# system component on every desktop that has a browser, and shipping it would
# turn a 6 MB AppImage into 150 MB.
#
# Source resolution, in order: $HERMIT_APP_BIN, $HERMIT_BIN, ./hermit, or a
# fresh build. A missing hermit-app is not fatal: the AppImage then runs the
# static binary and `hermit --app` says the build has no window.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${1:-$ROOT/dist}"
APPIMAGETOOL="${APPIMAGETOOL:-appimagetool}"

ARCH="$(uname -m)"
case "$ARCH" in
  x86_64)  APPIMAGE_ARCH=x86_64 ;;
  aarch64) APPIMAGE_ARCH=aarch64 ;;
  *) echo "unsupported arch: $ARCH" >&2; exit 1 ;;
esac

BIN="${HERMIT_BIN:-$ROOT/hermit}"
if [ ! -x "$BIN" ]; then
  echo "hermit not built; run: make hermit" >&2
  exit 1
fi

# The glibc/WebKit build. A release passes it in; otherwise look where CMake
# puts it, and if it is absent fall back to the static binary alone.
APP_BIN="${HERMIT_APP_BIN:-}"
if [ -z "$APP_BIN" ]; then
  for c in "$ROOT/build-linux-gui/hermit" "$ROOT/build/hermit"; do
    [ -x "$c" ] && APP_BIN="$c" && break
  done
fi
if [ -n "$APP_BIN" ] && [ -x "$APP_BIN" ]; then
  echo "app window: $APP_BIN"
else
  APP_BIN=""
  echo "app window: no glibc/WebKit build found; the AppImage will run" >&2
  echo "            the static binary, where --app has no window." >&2
fi

if ! command -v "$APPIMAGETOOL" >/dev/null 2>&1; then
  echo "appimagetool not found." >&2
  echo "  Download it from https://github.com/AppImage/appimagetool/releases" >&2
  echo "  and put it on PATH as 'appimagetool', or set APPIMAGETOOL=/path/to/it" >&2
  exit 1
fi

VERSION="$("$BIN" --version 2>/dev/null | awk '{print $2}')"
[ -n "$VERSION" ] || VERSION=0.0.0

WORK="$(mktemp -d "${TMPDIR:-/tmp}/hermit-appimage-XXXXXX")"
trap 'rm -rf "$WORK"' EXIT INT TERM

APPDIR="$WORK/Hermit.AppDir"
mkdir -p "$APPDIR/usr/bin" "$APPDIR/usr/share/applications" \
         "$APPDIR/usr/share/icons/hicolor/scalable/apps" \
         "$APPDIR/usr/share/metainfo" "$APPDIR/usr/share/doc/hermit"

cp "$BIN" "$APPDIR/usr/bin/hermit"
cp "$ROOT/LICENSE" "$APPDIR/usr/share/doc/hermit/LICENSE"
chmod 755 "$APPDIR/usr/bin/hermit"
if [ -n "$APP_BIN" ]; then
  cp "$APP_BIN" "$APPDIR/usr/bin/hermit-app"
  chmod 755 "$APPDIR/usr/bin/hermit-app"
fi
# UI Next disk bundles (not embedded).
if [ -f "$ROOT/web/ui-next.js" ] && [ -f "$ROOT/web/ui-next.css" ]; then
  mkdir -p "$APPDIR/usr/bin/web" "$APPDIR/usr/share/hermit/web"
  cp -f "$ROOT/web/ui-next.html" "$ROOT/web/ui-next.js" "$ROOT/web/ui-next.css" \
    "$APPDIR/usr/bin/web/"
  cp -f "$ROOT/web/ui-next.html" "$ROOT/web/ui-next.js" "$ROOT/web/ui-next.css" \
    "$APPDIR/usr/share/hermit/web/"
  if [[ -f "$ROOT/web/hermit-native-bridge.js" ]]; then
    cp -f "$ROOT/web/hermit-native-bridge.js" "$APPDIR/usr/bin/web/"
    cp -f "$ROOT/web/hermit-native-bridge.js" "$APPDIR/usr/share/hermit/web/"
  fi
fi

# --- desktop entry -------------------------------------------------------
cat > "$APPDIR/hermit.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=Hermit
GenericName=Coding Agent
Comment=Local coding agent with a native window and a terminal UI
Exec=hermit --app
TryExec=hermit
Icon=hermit
Terminal=false
Categories=Development;Utility;
Keywords=agent;ai;coding;llm;tui;app;
StartupNotify=true
StartupWMClass=hermit
DESKTOP
cp "$APPDIR/hermit.desktop" "$APPDIR/usr/share/applications/hermit.desktop"

# A terminal entry too: the TUI is the other half of the product, and a file
# manager cannot offer "run in terminal" from a Terminal=false entry.
cat > "$APPDIR/hermit-tui.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=Hermit (terminal)
GenericName=Coding Agent
Comment=Hermit in a terminal: the full TUI
Exec=hermit
Terminal=true
Icon=hermit
Categories=Development;Utility;
Keywords=agent;ai;coding;llm;tui;
DESKTOP
cp "$APPDIR/hermit-tui.desktop" \
   "$APPDIR/usr/share/applications/hermit-tui.desktop"

# --- AppRun --------------------------------------------------------------
# appimagetool normally symlinks AppRun to the executable. A shell wrapper is
# used instead so the runtime can pick a binary: APPDIR is set by the AppImage
# runtime itself and is the AppDir root inside the mount.
cat > "$APPDIR/AppRun" <<'APPRUN'
#!/bin/sh
# hermit-app is the build with the window, but it is dynamically linked
# against the system WebKitGTK: a machine without it (a minimal container, an
# old distro) would fail inside the loader, before any of our messages. So it
# is only used when the library is really there; everything else falls through
# to the static binary, which needs nothing.
HERE="${APPDIR:-$(cd "$(dirname "$0")" && pwd)}"
APP="$HERE/usr/bin/hermit-app"
PLAIN="$HERE/usr/bin/hermit"

have_webkit() {
  # ldconfig covers the merged-/usr cases; the explicit sonames cover the rest.
  [ -e /usr/lib/x86_64-linux-gnu/libwebkit2gtk-4.1.so.0 ] && return 0
  [ -e /usr/lib/x86_64-linux-gnu/libwebkit2gtk-4.0.so.0 ] && return 0
  command -v ldconfig >/dev/null 2>&1 &&
    ldconfig -p 2>/dev/null | grep -q 'libwebkit2gtk-4\.[01]\.so'
}

if [ -x "$APP" ] && have_webkit; then
  exec "$APP" "$@"
fi

# No window is possible here. `--app` (also what the desktop entry asks for)
# still has a way to show the UI: the browser front end. Say why, once, and
# use it; a silent TUI-in-a-window is the one outcome nobody can use.
# --app is dropped from the argument list, not appended: it would switch the
# engine back out of web mode.
if [ $# -eq 0 ]; then
  echo "hermit: no WebKitGTK on this system; opening the web front end instead" >&2
  exec "$PLAIN" --web --web-open
fi
if [ "$1" = "--app" ]; then
  shift
  echo "hermit: no WebKitGTK on this system; opening the web front end instead" >&2
  exec "$PLAIN" --web --web-open "$@"
fi
exec "$PLAIN" "$@"
APPRUN
chmod 755 "$APPDIR/AppRun"

# --- icon ----------------------------------------------------------------
# The motion kit's idle frame is the project's own mark; flatten it to a
# single SVG so the AppImage needs no external asset.
ICON_SRC="$ROOT/icons/agent-motion/icons/idle.svg"
if [ -f "$ICON_SRC" ]; then
  cp "$ICON_SRC" "$APPDIR/hermit.svg"
else
  # Fallback: a plain rounded square, so the build never depends on assets
  # that are not in the tree.
  cat > "$APPDIR/hermit.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64" width="64" height="64">
  <rect width="64" height="64" rx="14" fill="#3482ff"/>
  <text x="32" y="43" font-family="sans-serif" font-size="30" font-weight="700"
        text-anchor="middle" fill="#fff">H</text>
</svg>
SVG
fi
cp "$APPDIR/hermit.svg" "$APPDIR/usr/share/icons/hicolor/scalable/apps/hermit.svg"
# appimagetool wants a PNG .DirIcon: SVG is what it warns about and will
# refuse in a future release. rsvg-convert is not guaranteed, so a prerendered
# PNG from icons/ is tried first and the SVG itself is the last resort (still
# valid today, with a warning).
ICON_PNG="$ROOT/icons/agent-motion/hermit-256.png"
if command -v rsvg-convert >/dev/null 2>&1; then
  rsvg-convert -w 256 -h 256 "$APPDIR/hermit.svg" -o "$APPDIR/hermit.png"
elif [ -f "$ICON_PNG" ]; then
  cp "$ICON_PNG" "$APPDIR/hermit.png"
fi
if [ -f "$APPDIR/hermit.png" ]; then
  mkdir -p "$APPDIR/usr/share/icons/hicolor/256x256/apps"
  cp "$APPDIR/hermit.png" "$APPDIR/usr/share/icons/hicolor/256x256/apps/hermit.png"
  cp "$APPDIR/hermit.png" "$APPDIR/.DirIcon"
else
  cp "$APPDIR/hermit.svg" "$APPDIR/.DirIcon"
fi

# --- appstream metadata --------------------------------------------------
cat > "$APPDIR/usr/share/metainfo/hermit.appdata.xml" <<META
<?xml version="1.0" encoding="UTF-8"?>
<component type="desktop-application">
  <id>xyz.whcself.hermit</id>
  <name>Hermit</name>
  <summary>Local coding agent</summary>
  <description>
    <p>
      Hermit is a local coding agent: a native window, a terminal UI, and a C
      engine that talks to OpenAI-compatible providers. Files and shell
      commands stay on the machine; the model only sees what the tools read.
    </p>
    <p>
      The window uses the system's WebKitGTK 2, so nothing is bundled: on a
      machine without it, or in a terminal, the same AppImage runs the TUI and
      the browser front end instead.
    </p>
  </description>
  <url type="homepage">https://github.com/WHC2006/hermit</url>
  <metadata_license>CC0-1.0</metadata_license>
  <project_license>MIT</project_license>
  <launchable type="desktop-id">hermit.desktop</launchable>
  <releases>
    <release version="$VERSION" date="$(date +%Y-%m-%d)"/>
  </releases>
</component>
META

# --- build ---------------------------------------------------------------
mkdir -p "$OUT_DIR"
TARGET="$OUT_DIR/Hermit-$VERSION-$APPIMAGE_ARCH.AppImage"
echo "==> $TARGET"
# Build to a temp name and rename: writing over a path that is currently
# executing fails with "Text file busy" (an AppImage runs from the file
# itself), and a rename is atomic, so a running copy keeps its inode.
TMP_TARGET="$TARGET.new.$$"
# appimagetool downloads its type2 runtime from GitHub, and that URL now
# answers with a redirect it does not follow. Pass one with --runtime-file
# when it is around ($APPIMAGE_RUNTIME, or the usual cache paths); otherwise
# let appimagetool try, and it will say what to fetch.
RT="${APPIMAGE_RUNTIME:-}"
if [ -z "$RT" ]; then
  for c in "$ROOT/.gen/runtime-$APPIMAGE_ARCH" \
           "${XDG_CACHE_HOME:-$HOME/.cache}/appimage/runtime-$APPIMAGE_ARCH" \
           "/tmp/runtime-$APPIMAGE_ARCH"; do
    [ -f "$c" ] && RT="$c" && break
  done
fi
if [ -n "$RT" ]; then
  ARCH="$APPIMAGE_ARCH" "$APPIMAGETOOL" --no-appstream --runtime-file "$RT" \
    "$APPDIR" "$TMP_TARGET"
else
  ARCH="$APPIMAGE_ARCH" "$APPIMAGETOOL" --no-appstream "$APPDIR" "$TMP_TARGET"
fi
chmod 755 "$TMP_TARGET"
mv -f "$TMP_TARGET" "$TARGET"
# Same sidecar the other artifacts get, so a release upload (which picks up
# FILE.sha256 automatically) does not have to special-case the AppImage.
( cd "$OUT_DIR" && sha256sum "$(basename "$TARGET")" > "$(basename "$TARGET").sha256" )

echo
echo "built $TARGET"
echo "  size: $(du -h "$TARGET" | cut -f1)"
echo "  run:  ./$(basename "$TARGET") --version"
echo "        ./$(basename "$TARGET") --app"
