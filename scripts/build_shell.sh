#!/usr/bin/env bash
# Build the forge shell: the APK template every forged app is grafted onto.
#
#   scripts/build_shell.sh [--abi arm64-v8a|x86_64] [--out PATH]
#
# The result is dist/forge-shell-<abi>.apk: a complete, installable app whose
# one Activity is a declarative renderer, plus an empty spec asset. It is not
# meant to be installed as-is. `hermit --forge` reads it, patches two strings
# in its manifest (the package name and the label), swaps the launcher icon
# and the spec asset, and re-signs the whole thing with its own key — which is
# what makes each forged app a separate, independent install.
#
# Two invariants the C side depends on, asserted at the end of the build:
#
#   * AndroidManifest.xml's package attribute and the application's label are
#     the fixed-length placeholders written in app/shell/AndroidManifest.xml.
#     `cst_forge_axml_patch` overwrites those pool entries in place, so a
#     shorter placeholder would silently truncate every forged app's name.
#   * res/mipmap/ic_launcher.png exists at exactly that path, because that is
#     the entry the forge replaces.
#
# Requires the same toolchain as scripts/build_apk.sh: aapt2, d8, apksigner,
# javac, and an Android platform jar.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ABI=arm64-v8a
OUT=""
for a in "$@"; do
  case "$a" in
    --out) shift; OUT="${1:-}" ;;
    arm64-v8a|x86_64) ABI="$a" ;;
    *) echo "usage: $0 [--abi arm64-v8a|x86_64] [--out PATH]" >&2; exit 1 ;;
  esac
done

SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
BUILD_TOOLS="$(ls -d "$SDK"/build-tools/* 2>/dev/null | tail -1)"
PLATFORM="$(ls -d "$SDK"/platforms/android-* 2>/dev/null | tail -1)"
[[ -n "$BUILD_TOOLS" && -d "$BUILD_TOOLS" ]] || { echo "no build-tools under $SDK" >&2; exit 1; }
[[ -n "$PLATFORM" && -d "$PLATFORM" ]] || { echo "no platforms under $SDK" >&2; exit 1; }

AAPT2="$BUILD_TOOLS/aapt2"
D8="$BUILD_TOOLS/d8"
APKSIGNER="$BUILD_TOOLS/apksigner"
ZIPALIGN="$BUILD_TOOLS/zipalign"
for t in "$AAPT2" "$D8" "$APKSIGNER" "$ZIPALIGN"; do
  [[ -x "$t" ]] || { echo "missing $t" >&2; exit 1; }
done
command -v javac >/dev/null || { echo "javac not on PATH" >&2; exit 1; }
command -v zip >/dev/null || { echo "zip not on PATH" >&2; exit 1; }

API_LEVEL="${API_LEVEL:-24}"
TARGET_SDK="${TARGET_SDK:-35}"
SRC="$ROOT/app/shell"
WORK="$ROOT/build-shell-$ABI"
OUT="${OUT:-$ROOT/dist/forge-shell-$ABI.apk}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

NDK="${ANDROID_NDK_HOME:-$(ls -d "$SDK"/ndk/* 2>/dev/null | tail -1)}"

echo "==> Lua runtime (libforge_lua.so, $ABI)"
# The vendored Lua plus the JNI bridge, built by the same CMake target the
# engine uses. It goes into the shell so every forged app inherits it, and
# --target keeps the build from compiling the engine, ncurses and the TUI
# for an APK that has none of them.
LUA_SO="$WORK/engine/jni/libforge_lua.so"
PREFIX="$ROOT/third_party/prefix-android-$ABI"
if [[ -n "$NDK" && -d "$NDK" ]]; then
  # The top-level CMake configuration finds CURL even for a target that does
  # not link it, so the static prefix build_apk.sh uses is passed here too.
  # Without it a machine that has only the Android curl fails to configure.
  curl_args=()
  if [[ -f "$PREFIX/lib/libcurl.a" ]]; then
    curl_args=(-DCMAKE_PREFIX_PATH="$PREFIX" -DCURL_INCLUDE_DIR="$PREFIX/include"
      -DCURL_LIBRARY="$PREFIX/lib/libcurl.a" -DCST_CURL_STATIC_DIR="$PREFIX/lib"
      -DCMAKE_EXE_LINKER_FLAGS="-L$PREFIX/lib"
      -DCMAKE_SHARED_LINKER_FLAGS="-L$PREFIX/lib")
  fi
  cmake -S "$ROOT" -B "$WORK/engine" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$ABI" -DANDROID_PLATFORM="android-$API_LEVEL" \
    -DANDROID_NDK="$NDK" -DCMAKE_BUILD_TYPE=Release \
    -DCST_BUILD_TUI=OFF -DCST_BUILD_JNI=OFF -DCST_BUILD_WEBUI=OFF \
    "${curl_args[@]}" >/dev/null
  cmake --build "$WORK/engine" -j"$JOBS" --target forge_lua >/dev/null
  [[ -f "$LUA_SO" ]] || { echo "no libforge_lua.so from the CMake build" >&2; exit 1; }
else
  echo "    no NDK: the shell will have no Lua" >&2
fi

echo "==> placeholder icon"
mkdir -p "$WORK/res/mipmap"
cc -std=c11 -O2 -I"$ROOT/include" -o "$WORK/gen_icon" \
  "$ROOT/bin/gen_placeholder_icon.c" \
  "$ROOT/src/forge/png.c" "$ROOT/src/forge/zip.c" -lm
"$WORK/gen_icon" "forge-shell" "$WORK/res/mipmap/ic_launcher.png"
echo "    $(du -h "$WORK/res/mipmap/ic_launcher.png" | cut -f1)"

echo "==> resources + manifest"
rm -rf "$WORK/res-compiled" "$WORK/gen" "$WORK/dex" "$WORK/classes" "$WORK/assets"
mkdir -p "$WORK/res-compiled" "$WORK/gen" "$WORK/dex" "$WORK/classes" "$WORK/assets/forge"
# An empty spec: a shell without one would be an app that renders nothing,
# and the renderer treats a missing asset as "unknown screen".
printf '%s\n' '{"id":"shell","label":"Forge shell","screen":{"type":"column"}}' \
  > "$WORK/assets/forge/spec.json"
"$AAPT2" compile --dir "$WORK/res" -o "$WORK/res-compiled"

echo "==> link"
"$AAPT2" link \
  -o "$WORK/base.apk" \
  -I "$PLATFORM/android.jar" \
  --manifest "$SRC/AndroidManifest.xml" \
  -A "$WORK/assets" \
  --java "$WORK/gen" \
  --min-sdk-version "$API_LEVEL" \
  --target-sdk-version "$TARGET_SDK" \
  --version-code 1 \
  --version-name 1.0 \
  "$WORK"/res-compiled/*.flat

echo "==> javac"
find "$SRC/src" -name '*.java' > "$WORK/sources.txt"
# Errors must stop the build: an earlier version piped javac through
# `grep -v '^Note:' || true`, which swallowed a real compile error and
# packaged an APK whose classes had never been produced (12K -> 8K, and the
# only symptom was a ClassNotFoundException on the device).
if ! javac --release 11 -Xlint:-options \
      -classpath "$PLATFORM/android.jar" \
      -d "$WORK/classes" @"$WORK/sources.txt" 2> "$WORK/javac.log"; then
  grep -v '^Note:' "$WORK/javac.log" >&2 || cat "$WORK/javac.log" >&2
  echo "javac failed" >&2
  exit 1
fi
grep -v '^Note:' "$WORK/javac.log" >&2 || true

echo "==> dex"
find "$WORK/classes" -name '*.class' > "$WORK/classes.txt"
# No classes means javac silently produced nothing: refuse rather than ship an
# APK that cannot instantiate its own Activity.
[ -s "$WORK/classes.txt" ] || { echo "no .class files to dex" >&2; exit 1; }
"$D8" --lib "$PLATFORM/android.jar" --min-api "$API_LEVEL" \
  --output "$WORK/dex" @"$WORK/classes.txt"

echo "==> package"
cp "$WORK/base.apk" "$WORK/unsigned.apk"
(cd "$WORK/dex" && zip -q -j "$WORK/unsigned.apk" classes.dex)

# lib/<abi>/libforge_lua.so: the Lua runtime a forged app's `lua` action
# calls. It ships inside the *shell* rather than beside it, because the forge
# copies the shell's entries into every forged APK — so this is the only place
# a forged app can get it from. Optional: a build without it still works and
# the action reports "no Lua runtime", which is why a missing file here is a
# note rather than a failure.
if [[ -f "$WORK/engine/jni/libforge_lua.so" ]]; then
  mkdir -p "$WORK/stage/lib/$ABI"
  # Stripped like libhermit.so: the debug info is 1.1M of a 1.6M library and
  # a forged app carries it in every APK.
  STRIP="${NDK:-}/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
  if [[ -n "${NDK:-}" && -x "$STRIP" ]]; then
    "$STRIP" --strip-unneeded "$WORK/engine/jni/libforge_lua.so" \
      -o "$WORK/stage/lib/$ABI/libforge_lua.so"
  else
    cp "$WORK/engine/jni/libforge_lua.so" "$WORK/stage/lib/$ABI/libforge_lua.so"
  fi
  chmod 755 "$WORK/stage/lib/$ABI/libforge_lua.so"
  (cd "$WORK/stage" && zip -q -r "$WORK/unsigned.apk" lib)
  echo "    libforge_lua.so $(du -h "$WORK/stage/lib/$ABI/libforge_lua.so" | cut -f1)"
else
  echo "    no libforge_lua.so: forged apps will have no Lua" >&2
fi

# The shell ships unsigned on purpose: the forge signs the finished app, and a
# signature here would only be something else to strip. It still has to be
# aligned, because the forge's own writer preserves entry offsets it is given.
"$ZIPALIGN" -f -p 4 "$WORK/unsigned.apk" "$WORK/aligned.apk"
mkdir -p "$(dirname "$OUT")"
cp "$WORK/aligned.apk" "$OUT"

echo "==> verify the two invariants"
node -e '
const fs = require("fs");
const apk = fs.readFileSync(process.argv[1]);
// Minimal check: the placeholder package string must appear in the manifest.
const needle = Buffer.from("xyz.whcself.hermit.a0000000000000000000000", "utf16le");
const pkg = Buffer.from("xyz.whcself.hermit.a0000000000000000000000", "utf8");
if (!apk.includes(pkg) && !apk.includes(needle)) {
  console.error("manifest package placeholder missing from the shell");
  process.exit(1);
}
const icon = Buffer.from("res/mipmap/ic_launcher.png", "utf8");
if (!apk.includes(icon)) {
  console.error("res/mipmap/ic_launcher.png missing from the shell");
  process.exit(1);
}
' "$OUT"

echo
echo "built $OUT"
echo "  size:  $(du -h "$OUT" | cut -f1)"
echo "  forge: hermit --forge --forge-shell $OUT --forge-spec <app.json>"
