#!/bin/sh
# Build a Linux AppImage for hermit.
#
#   scripts/build_appimage.sh [output-dir]
#
# An AppImage is a squashfs image with a runtime prepended: the user
# downloads one file, chmod +x, and runs it. No install, no root, no
# dependencies beyond a glibc userland that the binary was built against.
#
# The binary is static-linked against everything but libc/libm/libpthread
# (curl, ncurses, cJSON, monocypher, sashidown are all in-tree or static),
# so the AppDir is small: the executable, a desktop entry and an icon.
#
# Source resolution, in order: $HERMIT_BIN, ./hermit, or a fresh build.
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
         "$APPDIR/usr/share/metainfo"

cp "$BIN" "$APPDIR/usr/bin/hermit"
chmod 755 "$APPDIR/usr/bin/hermit"
# AppRun is what the runtime executes; the name inside usr/bin is what the
# desktop entry points at, so both must agree.
ln -sf usr/bin/hermit "$APPDIR/AppRun"

# --- desktop entry -------------------------------------------------------
cat > "$APPDIR/hermit.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=Hermit
GenericName=Coding Agent
Comment=Local coding agent with a terminal UI and an embedded web front end
Exec=hermit
Icon=hermit
Terminal=true
Categories=Development;Utility;
Keywords=agent;ai;coding;llm;tui;
StartupNotify=false
DESKTOP
cp "$APPDIR/hermit.desktop" "$APPDIR/usr/share/applications/hermit.desktop"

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
# appimagetool wants a .DirIcon (or a top-level PNG named after Icon=); an
# SVG copy at the top level satisfies it and gives file managers the mark.
cp "$APPDIR/hermit.svg" "$APPDIR/.DirIcon"

# --- appstream metadata --------------------------------------------------
cat > "$APPDIR/usr/share/metainfo/hermit.appdata.xml" <<META
<?xml version="1.0" encoding="UTF-8"?>
<component type="console-application">
  <id>xyz.whcself.hermit</id>
  <name>Hermit</name>
  <summary>Local coding agent</summary>
  <description>
    <p>
      Hermit is a local coding agent: a terminal UI, an embedded web front
      end, and a C engine that talks to OpenAI-compatible providers. Files
      and shell commands stay on the machine; the model only sees what the
      tools read.
    </p>
  </description>
  <url type="homepage">https://git.whcself.xyz/WHC/Hermit</url>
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
ARCH="$APPIMAGE_ARCH" "$APPIMAGETOOL" --no-appstream "$APPDIR" "$TMP_TARGET"
chmod 755 "$TMP_TARGET"
mv -f "$TMP_TARGET" "$TARGET"

echo
echo "built $TARGET"
echo "  size: $(du -h "$TARGET" | cut -f1)"
echo "  run:  ./$(basename "$TARGET") --version"
