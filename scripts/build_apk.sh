#!/usr/bin/env bash
# Build the Android APK for Hermit.
#
#   scripts/build_apk.sh [--debug] [--install] [--abi arm64-v8a|x86_64]
#
# The APK is one process: lib/<abi>/libhermit.so is the C engine plus a thin
# JNI bridge, the page in assets/web/ is the same web/ front end the desktop
# serves, and MainActivity hands the page a JavaScript bridge instead of a
# URL. Nothing listens on a port and no child process exists, so there is no
# loopback HTTP to enable and no "engine did not print its port" failure.
#
# No Gradle: one activity and no third-party libraries, so aapt2 + javac +
# d8 + apksigner are the whole toolchain and the build stays reproducible
# from a shell.
#
# Requires: ANDROID_NDK_HOME, $ANDROID_HOME (or ~/android-sdk) with
# build-tools + platforms, and a JDK.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ABI=arm64-v8a
DO_INSTALL=0
DEBUG=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --install) DO_INSTALL=1 ;;
    --debug) DEBUG=1 ;;
    --abi)
      [[ $# -ge 2 ]] || { echo "usage: $0 [--debug] [--install] [--abi arm64-v8a|x86_64]" >&2; exit 1; }
      ABI="$2"
      shift
      ;;
    arm64-v8a|x86_64) ABI="$1" ;;
    *) echo "usage: $0 [--debug] [--install] [--abi arm64-v8a|x86_64]" >&2; exit 1 ;;
  esac
  shift
done
case "$ABI" in
  arm64-v8a|x86_64) ;;
  *) echo "unknown abi: $ABI (arm64-v8a|x86_64)" >&2; exit 1 ;;
esac

SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
NDK="${ANDROID_NDK_HOME:-$(ls -d "$SDK"/ndk/* 2>/dev/null | tail -1)}"
BUILD_TOOLS="$(ls -d "$SDK"/build-tools/* 2>/dev/null | tail -1)"
PLATFORM="$(ls -d "$SDK"/platforms/android-* 2>/dev/null | tail -1)"
[[ -n "$NDK" && -d "$NDK" ]] || { echo "set ANDROID_NDK_HOME (no NDK under $SDK/ndk)" >&2; exit 1; }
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

API_LEVEL="${API_LEVEL:-24}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
OUT="$ROOT/dist"
WORK="$ROOT/build-apk-$ABI"
PREFIX="$ROOT/third_party/prefix-android-$ABI"
VERSION="$(sed -n 's/^#define CST_VERSION_\(MAJOR\|MINOR\|PATCH\) \([0-9]*\)$/\2/p' \
  "$ROOT/include/cst_version.h" | paste -sd.)"
[[ -n "$VERSION" ]] || VERSION=0.0.0

echo "==> engine + JNI bridge ($ABI, API $API_LEVEL)"
if [[ ! -f "$PREFIX/lib/libcurl.a" ]]; then
  echo "missing $PREFIX/lib/libcurl.a -- run scripts/build_third_party_android.sh $ABI all" >&2
  exit 1
fi
bash "$ROOT/scripts/build_lazybox_embed.sh" "android-$ABI"
LB_A="$ROOT/third_party/lazybox-lib/android-$ABI/liblazybox-android.a"
[[ -f "$LB_A" ]] || { echo "missing $LB_A" >&2; exit 1; }
cmake -S "$ROOT" -B "$WORK/engine" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI="$ABI" -DANDROID_PLATFORM="android-$API_LEVEL" -DANDROID_NDK="$NDK" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$PREFIX" \
  -DCURL_INCLUDE_DIR="$PREFIX/include" -DCURL_LIBRARY="$PREFIX/lib/libcurl.a" \
  -DCMAKE_EXE_LINKER_FLAGS="-L$PREFIX/lib" \
  -DCMAKE_SHARED_LINKER_FLAGS="-L$PREFIX/lib" \
  -DCST_CURL_STATIC_DIR="$PREFIX/lib" \
  -DCST_BUILD_JNI=ON \
  -DCST_BUILD_TUI=OFF -DCST_BUILD_WEBUI=ON -DCST_BUNDLE_BUSYBOX=OFF \
  -DCST_EMBED_LAZYBOX=ON -DCST_LAZYBOX_LIB="$LB_A" >/dev/null
cmake --build "$WORK/engine" -j"$JOBS" --target hermit_jni >/dev/null
SO="$WORK/engine/jni/libhermit.so"
[[ -f "$SO" ]] || { echo "no libhermit.so from the CMake build" >&2; exit 1; }
STRIP="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
[[ -x "$STRIP" ]] || STRIP="$(command -v llvm-strip || command -v strip)"
"$STRIP" --strip-unneeded "$SO" -o "$WORK/libhermit.so"
echo "    $(du -h "$WORK/libhermit.so" | cut -f1)"

echo "==> page assets"
rm -rf "$WORK/assets"
mkdir -p "$WORK/assets/web"
cp "$ROOT/LICENSE" "$WORK/assets/LICENSE.txt"
# The same directory the engine embeds for --web: one front end, two hosts.
cp "$ROOT"/web/*.html "$ROOT"/web/*.js "$ROOT"/web/*.css "$WORK/assets/web/"
echo "    $(ls "$WORK/assets/web" | wc -l) files, $(du -sh "$WORK/assets/web" | cut -f1)"

# The forge shell template: the APK the forge grafts every spec onto. It is
# one asset because a phone has no dist/ directory and no way to fetch one —
# without it /api/forge answers ready:false and nothing can be forged on the
# device at all. Engine.stageShellTemplate() unpacks it before the engine
# starts and points HERMIT_FORGE_SHELL at the copy. Built here rather than
# required beforehand so `scripts/build_apk.sh` alone produces a phone that
# can forge.
echo "==> forge shell template"
SHELL_APK="$ROOT/dist/forge-shell-$ABI.apk"
if [[ ! -f "$SHELL_APK" ]]; then
  echo "    building $SHELL_APK"
  bash "$ROOT/scripts/build_shell.sh" "$ABI" >/dev/null
fi
mkdir -p "$WORK/assets/forge"
cp "$SHELL_APK" "$WORK/assets/forge/forge-shell.apk"
echo "    $(du -h "$WORK/assets/forge/forge-shell.apk" | cut -f1)"

echo "==> resources"
rm -rf "$WORK/res-compiled" "$WORK/gen" "$WORK/dex" "$WORK/apk"
mkdir -p "$WORK/res-compiled" "$WORK/gen" "$WORK/dex" "$WORK/apk"
"$AAPT2" compile --dir "$ROOT/app/android/res" -o "$WORK/res-compiled"

echo "==> link resources"
"$AAPT2" link \
  -o "$WORK/apk/base.apk" \
  -I "$PLATFORM/android.jar" \
  --manifest "$ROOT/app/android/AndroidManifest.xml" \
  -A "$WORK/assets" \
  --java "$WORK/gen" \
  --min-sdk-version "$API_LEVEL" \
  --target-sdk-version 35 \
  --version-code "$(printf '%s' "$VERSION" | awk -F. '{printf "%d%02d%02d", $1, $2, $3}')" \
  --version-name "$VERSION" \
  "$WORK"/res-compiled/*.flat

echo "==> javac"
mkdir -p "$WORK/classes"
find "$ROOT/app/android/src" "$WORK/gen" -name '*.java' > "$WORK/sources.txt"
# --release 11, not -source 8: lambda metafactory lives in java.base, which
# -source 8 hides when the JDK is newer than 8. d8 desugars the rest.
# Errors must stop the build: piping javac through `grep -v '^Note:' || true`
# swallows a failed compile and packages an APK whose classes never existed
# (the only symptom being a ClassNotFoundException on the device).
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
[ -s "$WORK/classes.txt" ] || { echo "no .class files to dex" >&2; exit 1; }
"$D8" --lib "$PLATFORM/android.jar" --min-api "$API_LEVEL" \
  --output "$WORK/dex" @"$WORK/classes.txt"

echo "==> package"
cp "$WORK/apk/base.apk" "$WORK/apk/unsigned.apk"
# lib/<abi>/lib<name>.so is where the platform unpacks and (for a JNI
# library) registers a path in java.library.path.
mkdir -p "$WORK/stage/lib/$ABI"
cp "$WORK/libhermit.so" "$WORK/stage/lib/$ABI/libhermit.so"
chmod 755 "$WORK/stage/lib/$ABI/libhermit.so"
(cd "$WORK/stage" && zip -q -r "$WORK/apk/unsigned.apk" lib)
(cd "$WORK/dex" && zip -q -j "$WORK/apk/unsigned.apk" classes.dex)

echo "==> align + sign"
"$ZIPALIGN" -f -p 4 "$WORK/apk/unsigned.apk" "$WORK/apk/aligned.apk"
mkdir -p "$OUT"
APK="$OUT/hermit-$VERSION-$ABI.apk"

# One key, every build, so a fresh CI checkout, a rebuild on another machine
# and a local build all sign with the same certificate and an installed APK
# can be updated in place. Priority:
#   1. --debug                       throwaway key in the build tree, so a
#                                    debug APK never matches a release one
#   2. HERMIT_SIGNING_SEED / HERMIT_SIGNING_SEED_FILE
#                                    RSA key + self-signed cert derived
#                                    deterministically from the seed by
#                                    scripts/android_signing_key.py (CI writes
#                                    the SHA_512_KEY secret to
#                                    HERMIT_SIGNING_SEED_FILE)
#   3. HERMIT_KEYSTORE / _PASS / _ALIAS / _KEY_PASS
#                                    an existing .jks (CI: ANDROID_KEYSTORE_B64)
#   4. app/android/hermit-release.jks checked in next to the manifest
if [[ "$DEBUG" == 1 ]]; then
  KS="$WORK/keystore-debug.jks"
  KS_PASS=android
  KEY_ALIAS=hermit
  KEY_PASS=android
  [[ -f "$KS" ]] || keytool -genkeypair -keystore "$KS" -storepass "$KS_PASS" \
    -keypass "$KEY_PASS" -alias "$KEY_ALIAS" -keyalg RSA -keysize 2048 \
    -validity 10000 -dname "CN=Hermit Debug" >/dev/null 2>&1
  "$APKSIGNER" sign --ks "$KS" --ks-pass "pass:$KS_PASS" \
    --key-pass "pass:$KEY_PASS" --ks-key-alias "$KEY_ALIAS" \
    --out "$APK" "$WORK/apk/aligned.apk"
elif [[ -n "${HERMIT_SIGNING_SEED:-}" || -n "${HERMIT_SIGNING_SEED_FILE:-}" ]]; then
  command -v python3 >/dev/null || { echo "python3 needed to derive the signing key" >&2; exit 1; }
  SIGN_DIR="$WORK/signing"
  rm -rf "$SIGN_DIR"
  if [[ -n "${HERMIT_SIGNING_SEED_FILE:-}" ]]; then
    python3 "$ROOT/scripts/android_signing_key.py" \
      --seed-file "$HERMIT_SIGNING_SEED_FILE" --out-dir "$SIGN_DIR" >/dev/null
  else
    printf '%s' "$HERMIT_SIGNING_SEED" | python3 "$ROOT/scripts/android_signing_key.py" \
      --seed-file - --out-dir "$SIGN_DIR" >/dev/null
  fi
  "$APKSIGNER" sign --key "$SIGN_DIR/hermit-signing.pk8" \
    --cert "$SIGN_DIR/hermit-signing.x509.pem" \
    --out "$APK" "$WORK/apk/aligned.apk"
else
  KS="${HERMIT_KEYSTORE:-$ROOT/app/android/hermit-release.jks}"
  KS_PASS="${HERMIT_KEYSTORE_PASS:-hermit-release}"
  KEY_ALIAS="${HERMIT_KEY_ALIAS:-hermit}"
  KEY_PASS="${HERMIT_KEY_PASS:-$KS_PASS}"
  [[ -f "$KS" ]] || {
    echo "missing keystore $KS (set HERMIT_SIGNING_SEED_FILE, HERMIT_KEYSTORE or restore app/android/hermit-release.jks)" >&2
    exit 1
  }
  "$APKSIGNER" sign --ks "$KS" --ks-pass "pass:$KS_PASS" \
    --key-pass "pass:$KEY_PASS" --ks-key-alias "$KEY_ALIAS" \
    --out "$APK" "$WORK/apk/aligned.apk"
fi

echo
echo "built $APK"
echo "  size:  $(du -h "$APK" | cut -f1)"
echo "  cert:  $("$APKSIGNER" verify --print-certs "$APK" | sed -n 's/.*certificate SHA-256 digest: //p' | head -1)"
echo "  check: $APKSIGNER verify --print-certs $APK | head -3"
echo "  install: adb install -r $APK"

if [[ "$DO_INSTALL" == 1 ]]; then
  ADB="${ADB:-adb}"
  command -v "$ADB" >/dev/null || { echo "adb not on PATH" >&2; exit 1; }
  "$ADB" install -r "$APK"
  "$ADB" shell am start -n xyz.whcself.hermit/.MainActivity
fi
