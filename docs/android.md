# CST-agent on Android

The engine runs on the phone as a plain bionic binary -- no Termux, no proot,
no second process for the UI to talk to. It is the same C core the CLI/TUI and
`--web` API use, cross-compiled with the NDK.

There is no native GUI in this repository. A front end is an external client:
either in-process against `libcstcore.a` + `cst_agent_hooks_t`, registering
platform tools under the owner `app:android`, or remote over `cst-webui/1`.

The browser front end (`web/`) is the one shipped here. On a phone it runs
inside the app: `libhermit.so` is the same C core plus
`app/android/jni/hermit_jni.c`, and the page calls `cst-webui/1` handlers
through a JavaScript bridge instead of HTTP. `scripts/build_apk.sh` packages
that as an installable APK.

Two scripts cover the engine side:

| script | what it does |
| --- | --- |
| `scripts/build_third_party_android.sh ABI [all\|mbedtls\|curl]` | static mbedTLS + libcurl into `third_party/prefix-android-ABI` |
| `scripts/build_android.sh [ABI] [--push] [--run] [--run-tests]` | `libcstcore.a`, `hermit`, the test binaries; optional push and on-device run |
| `scripts/build_apk.sh [--debug] [--install] [--abi ABI]` | the installable APK (engine + WebView shell) |

## Toolchain

NixOS: nixpkgs carries the NDK (the Android SDK license makes it unfree, hence
the flag; the packaged NDK has a patched interpreter, so its clang runs here):

```sh
export ANDROID_NDK_HOME=$(NIXPKGS_ALLOW_UNFREE=1 nix build --impure --no-link \
  --print-out-paths 'nixpkgs#androidenv.androidPkgs.ndk-bundle')/libexec/android-sdk/ndk-bundle
```

`adb` comes from `nix-shell -p android-tools`; the builds need cmake, ninja and
curl. End to end:

```sh
nix-shell -p cmake ninja curl android-tools --run '
  JOBS=16 ./scripts/build_third_party_android.sh arm64-v8a all'
nix-shell -p cmake ninja curl android-tools --run '
  JOBS=16 ./scripts/build_android.sh arm64-v8a --push --run'
```

`--run` finishes with the two smoke checks on the device (`hermit
--version` and `tests/test_embed`, the in-process embedding contract);
`--run-tests` builds the whole `tests/` suite, pushes it and runs every binary
on the phone, printing a pass/fail line per test.

## What is Android-specific

* **API level 24** (`API_LEVEL=24`): bionic provides threads, `exec` and
  `/system/etc/security/cacerts`, which is where libcurl is pointed
  (`CURL_CA_PATH`). Bump the level if a newer syscall or CA layout is needed.
* **No TUI on the phone**: `-DCST_BUILD_TUI=OFF` -- there is no ncurses on
  Android. The APK build (`scripts/build_apk.sh`) turns the WebUI *on*
  (`-DCST_BUILD_WEBUI=ON`) and builds `libhermit.so`
  (`-DCST_BUILD_JNI=ON`), so the phone gets the same `web/` front end the
  desktop serves, driven over the JNI bridge. A client that would rather go
  in-process without a WebView links `libcstcore.a` + `cst_agent_hooks_t` and
  registers platform tools under the owner `app:android` instead;
  `src/webui_stub.c` replaces the server for that shape of build.
* **Sandbox**: `src/sandbox_exec.c` only enables the seccomp/Landlock paths
  under `defined(__linux__) && !defined(__ANDROID__)`, so the phone build gets
  the plain exec path -- the same rule the Termux build follows.
  The seccomp supervisor used to compile in and the probe reported "seccomp",
  but on the device a write outside the workspace was not denied
  (`tests/test_sandbox.c:308`), so the phone build now reports no sandbox
  instead of one that does not hold.
* **sashidown** is built per ABI (`vendor/sashidown/libsashidown-<abi>.a`) with
  the NDK's `aarch64-linux-android24-clang` wrapper: CMake's compiler is plain
  clang and keeps `--target`/`--sysroot` in its own variables, which the
  vendored makefile cannot see. The host archive stays host-built.
* **Static libcurl** needs `-L$PREFIX/lib` on the link line, because curl's own
  CMake config lists its mbedTLS dependencies as `-l` flags rather than paths.

## Status

* arm64-v8a, Android 16 (NX789J): `hermit` runs, `tests/test_embed` passes.
* The whole suite runs on the device (`scripts/build_android.sh arm64-v8a
  --run-tests`): 36/36 after the diff test learned to tell toybox's `diff` from
  GNU diffutils.
* arm64-v8a, Android 17 / SDK 37 (Lenovo TB711FU): the APK installs and runs a
  real turn end to end -- the engine in-process behind the JNI bridge, `web/`
  in a WebView, key entered through the in-page setup sheet. 46 real turns
  with a live provider key (chat and shell-tool rounds) passed with no page
  errors. Both orientations lay out correctly (portrait collapses the session
  rail into a drawer).

### Full screen

Both activities (Hermit itself and a forged app's shell) hide the status and
navigation bars in `onCreate` and draw behind them, so the page owns the whole
display. `BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE` keeps them reachable: an edge
swipe brings a translucent bar back for a few seconds, which is what a
full-screen app is supposed to do rather than swallowing the device's own
navigation.

Two things this had to get right, both found on the device rather than in
review:

* **`getWindow().getInsetsController()` throws a `NullPointerException` before
  a content view exists.** It dereferences the window's `DecorView`, which is
  null until `setContentView`. Called first in `onCreate` -- the natural place
  -- the app died before its first frame. `getWindow().getDecorView()
  .getWindowInsetsController()` installs the decor view first and works at any
  point.
* **The IME is not a system bar.** `WindowInsets.Type.ime()` is deliberately
  excluded from the hide: keyboard visibility changes the layout height and
  must not be suppressed permanently. `absorbImeInsets` handles it (below).

Verified on the tablet: `dumpsys window` reports
`InsetsSource type=statusBars visible=false` and
`type=navigationBars visible=false`, the app frame is the full
`[0,0][3840,2560]`, and `innerHeight` equals the display height.

### The soft keyboard

From targetSdk 35 the activity is edge-to-edge and `adjustResize` no longer
shrinks the window. The IME arrives as a *window inset*, and a WebView that
ignores it keeps its full height while panning its content up -- the header
and the first message slide off the display and the composer ends up under
the keyboard. Measured on the test tablet (1280x853, WebView 157):

| | `innerHeight` | `visualViewport` | `.app` height | composer bottom |
|---|---|---|---|---|
| keyboard closed | 853 | top 0, height 853 | 853 | 853 |
| keyboard open, unfixed | 853 | **top 271**, height 582 | 853 | 853 |
| keyboard open, fixed | **582** | top 0, height 582 | 582 | 582 |

The fix is in `MainActivity.absorbImeInsets`: an
`OnApplyWindowInsetsListener` sets the WebView's `bottomMargin` to
`WindowInsets.Type.ime().bottom`, so the view's *box* is what shrinks and the
page's `100%` height follows it. A bottom **padding** looks equivalent and is
not -- the viewport is the view's box, not its content box, so the page kept
its full height with a dead strip underneath (that was the first attempt,
measured, and it did nothing).

The system-bar insets are deliberately left alone: the page already handles
them with `env(safe-area-inset-*)`, and subtracting them here as well would
leave a strip of dead space under the composer whenever the keyboard is shut.

## The shell in one paragraph

`MainActivity` reads the seven page assets from the APK into memory, keeps
`window.Engine` bound to `Engine.Bridge`, and lets `shouldInterceptRequest`
answer `http://hermit.local/` from that map, so the origin is a name and not a
socket. `Engine.start` points `HOME`/`TMPDIR` at the app's own directories and
calls `cst_webui_open()`; every `window.Engine.request()` then runs the same
handler `hermit --web` would run, against a connection that is a struct in
memory (`cst_http_call`). Nothing listens on a port, no cleartext traffic is
enabled, and the only socket the app opens is libcurl's TLS call to the
provider. A page error is visible in the page: if the library will not load or
the engine will not start, the reason is rendered instead of a blank screen.

## Foreground service and session resume

The APK stays **one process** with the same WebView UI. A long turn or job
must not die just because the Activity was destroyed or the user left for the
launcher:

| piece | role |
| --- | --- |
| `HermitService` | `dataSync` foreground service; low-importance notification |
| Notification tap | `PendingIntent` → `MainActivity` (`singleTop`) with the open session id |
| `MainActivity.onDestroy` | Does **not** always call `Engine.stop()`: if the engine is busy, the FGS keeps the process; once idle after the Activity is destroyed, the service releases the engine. Pressing Home keeps the Activity (and engine) in the back stack |
| Disk resume | `Engine.start` → `cst_agent_create` → `cst_agent_store_resolve_default`, same as the CLI: after a hard kill the store's current session is opened again |

`POST_NOTIFICATIONS` is requested on API 33+ so the shade entry is visible;
without the grant the FGS still starts (OEM may hide the notification). There
is no second process and no Compose rewrite.

## Interactive PTY (WebView)

The shared `web/` UI opens a real terminal via `POST /api/pty/*` (see
[webui.md](webui.md)). Hermit owns the PTY master (`/dev/ptmx` on Android).
With the embedded lazybox (`CST_HAS_LAZYBOX`, as in the APK) the forked child
runs `lazybox sh` in process — the APK cannot self-exec `hermit --lazybox-sh`,
so this is the Android equivalent of the desktop single-file PTY slave.
Without the embed it falls back to `lazybox`/`busybox` beside the binary / on
`PATH`, then `os_resolve_shell` (`/system/bin/sh`). Session rows
in the rail are enterable on phone (drawer + 「进入」 affordance); `/term`
and the top-bar terminal button open the VT overlay. Long-lived PTY sessions
reuse the same FGS keep-alive as agent turns.

## Provider setup and hardware keyboards

The WebView is the only console on a phone, so the in-page **提供商与 API key**
sheet is the way to configure a provider: `/api/state` reports `key_set:false`
on a fresh install, the page opens the sheet automatically, and it saves the
provider, API base URL, model and key through the same `POST /api/provider` /
`POST /api/config` endpoints the desktop uses (`credentials` stays 0600). The
sheet also carries approval / mode / Plan switches that are otherwise top-bar
buttons hidden on narrow screens.

The Activity makes the WebView focusable and requests focus after
`setContentView`. A Bluetooth or dock keyboard's Ctrl+P / Ctrl+K / Ctrl+J /
Ctrl+` / Shift+Tab shortcuts are then delivered to the page's keydown handler
instead of being dropped while the WebView has no focus. Touch users reach the
same actions from the top-bar gear button, the command palette and the setup
sheet.
