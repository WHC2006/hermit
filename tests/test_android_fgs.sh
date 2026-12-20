#!/bin/sh
# Host-side contract check for Android FGS + session resume wiring.
# No SDK required: greps the Manifest and Java sources the APK build packages.
set -eu
ROOT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
M="$ROOT/app/android/AndroidManifest.xml"
fail=0

check() {
  needle=$1
  file=$2
  label=$3
  if ! grep -q "$needle" "$file"; then
    echo "FAIL: missing $label ($needle) in $file" >&2
    fail=$((fail + 1))
  fi
}

check 'android.permission.FOREGROUND_SERVICE"' "$M" "FOREGROUND_SERVICE permission"
check 'android.permission.FOREGROUND_SERVICE_DATA_SYNC"' "$M" "DATA_SYNC FGS permission"
check 'android.permission.POST_NOTIFICATIONS"' "$M" "POST_NOTIFICATIONS permission"
check 'android:name=".HermitService"' "$M" "HermitService declaration"
check 'android:foregroundServiceType="dataSync"' "$M" "dataSync FGS type"
check 'android:launchMode="singleTop"' "$M" "singleTop for notification taps"

S="$ROOT/app/android/src/xyz/whcself/hermit"
check 'class HermitService' "$S/HermitService.java" "HermitService class"
check 'EXTRA_SESSION_ID' "$S/HermitService.java" "session deep-link extra"
check 'Engine.isBusy()' "$S/MainActivity.java" "busy check before Engine.stop"
check 'HermitService.ensureRunning' "$S/MainActivity.java" "FGS start from Activity"
check 'nativeSessionId' "$S/Engine.java" "session id JNI"
check 'nativeSwitchSession' "$S/Engine.java" "session switch JNI"
check 'nativeSessionId' "$ROOT/app/android/jni/hermit_jni.c" "JNI session id"
check 'nativeSwitchSession' "$ROOT/app/android/jni/hermit_jni.c" "JNI session switch"
check '__hermitResume' "$ROOT/ui-next/src/App.tsx" "UI Next resume hook"

if [ "$fail" -ne 0 ]; then
  echo "test_android_fgs: $fail check(s) failed" >&2
  exit 1
fi
echo "test_android_fgs: OK"
