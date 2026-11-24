#!/usr/bin/env bash
# Build the browser-demo rootfs: a minimal initramfs holding a static hermit
# and the tcc toolchain it can call from run_shell.
#
#   scripts/build_demo_rootfs.sh [outdir]
#
# Everything is built inside podman with an Alpine (musl) image, so the host
# distribution does not matter and nothing is installed on it. The result is
# $(outdir)/initramfs.cpio.gz plus the intermediate root/ tree.
#
# Why static: the image is booted by an emulator in the visitor's browser
# (v86) and later by qemu here. A glibc dynamic binary would drag in a loader
# and a matching libc; a static musl binary is one file that runs anywhere.
#
# Why tcc and not gcc: 1.1 MB against ~100 MB for a C compiler toolchain, and
# it compiles C fast enough to be usable inside an emulator.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$ROOT/build-demo}"
IMAGE="docker.io/library/alpine:latest"
TCC_COMMIT="${CST_TCC_COMMIT:-f6385c05308f715bdd2c06336801193a21d69b50}"

# Static-lib set for the hermit link. Alpine keeps the static archives in the
# *-static packages; libcurl.a ships in curl-dev.
CURL_LIBS_STATIC="-lcurl -lssl -lcrypto -lz -lzstd -lbrotlidec -lbrotlicommon -lnghttp2 -lcares -lidn2 -lpsl -lunistring"

mkdir -p "$OUT"
WORK="$OUT/work"
rm -rf "$WORK"
mkdir -p "$WORK"

show() { printf '\n=== %s\n' "$*"; }

# podman relabels a :z mount, which fails when the tree holds files another
# user owns (.git/objects on a shared checkout, for one). Copy the sources
# instead: the build writes object files, so the checkout must not be mounted
# read-only anyway, and a copy also keeps the real tree clean.
SRC="$OUT/src"
mkdir -p "$SRC"
tar -C "$ROOT" -cf - \
  --exclude=.git --exclude=build-demo --exclude='*.o' --exclude='*.a' \
  . 2>/dev/null | tar -C "$SRC" -xf -

# ---------------------------------------------------------------- build stage
show "building hermit + tcc inside alpine (musl)"
podman run --rm \
  -v "$SRC":/src:z \
  -v "$WORK":/out:z \
  -e "CURL_LIBS_STATIC=$CURL_LIBS_STATIC" \
  -e "TCC_COMMIT=$TCC_COMMIT" \
  "$IMAGE" sh -euc '
apk add --no-cache build-base curl tar bash linux-headers \
  curl-dev curl-static ncurses-dev ncurses-static zlib-dev zlib-static \
  openssl-dev openssl-libs-static brotli-dev brotli-static zstd-dev zstd-static \
  libidn2-dev libidn2-static libpsl-dev libpsl-static nghttp2-dev nghttp2-static \
  libunistring-static >/dev/null

# sashidown must be rebuilt: a prebuilt .a from a host build is not -fPIE and
# the static-pie link refuses it with "relocation R_X86_64_32 ... recompile
# with -fPIE".
cd /src
make -C vendor/sashidown clean >/dev/null 2>&1 || true
rm -f vendor/sashidown/*.o vendor/sashidown/*.a

STATIC=1 CURL_LIBS="$CURL_LIBS_STATIC" make -j"$(nproc)" hermit >/dev/null 2>&1
cp hermit /out/hermit
strip --strip-all /out/hermit

# tcc: the distro package ships no crt1.o/libtcc1.a, so build the pinned
# snapshot. --config-bcheck=no is required on musl: bcheck.c uses
# __ctype_b_loc in a way this compiler rejects ("pointer expected"), and the
# bounds checker is an optional debugging feature.
mkdir -p /b && cd /b
curl -fsSL --max-time 300 -o t.tgz \
  "https://github.com/TinyCC/tinycc/archive/$TCC_COMMIT.tar.gz"
tar xzf t.tgz && cd tinycc-*
# Three settings matter here and none of them are the default:
#   --config-bcheck=no   bcheck.c fails to compile against musl
#                        (__ctype_b_loc, "pointer expected")
#   --config-musl        target musl rather than glibc
#   --elfinterp          without it tcc bakes /lib64/ld-linux-x86-64.so.2
#                        (the glibc loader) into every program it links, so
#                        `tcc -o t t.c && ./t` runs on the build host and then
#                        dies inside the image with "not found"
./configure --prefix=/opt/tcc --cc=cc --config-bcheck=no --config-musl \
  --elfinterp=/lib/ld-musl-x86_64.so.1 >/dev/null
make -j"$(nproc)" >/dev/null
make install >/dev/null
mkdir -p /out/tcc
cp -a /opt/tcc/. /out/tcc/
' 2>&1 | tail -5

show "collected"
ls -la "$WORK"

# ------------------------------------------------------------------- rootfs
show "assembling rootfs"
R="$OUT/rootfs"
rm -rf "$R"
mkdir -p "$R"/{bin,sbin,etc,proc,sys,dev,tmp,usr/bin,usr/lib,usr/include,opt,root,workspace}

# busybox from alpine, static
podman run --rm -v "$WORK":/out:z "$IMAGE" sh -euc '
apk add --no-cache busybox-static >/dev/null
cp /bin/busybox /out/busybox
'
cp "$WORK/busybox" "$R/bin/busybox"
for a in sh ls cat cp mv rm mkdir echo grep sed awk sleep mount umount \
         ps kill date head tail wc sort uniq find xargs chmod true false \
         printf test env id touch df du readlink dirname basename cut tr \
         ifconfig stty base64; do
  ln -sf busybox "$R/bin/$a"
done

# hermit itself
cp "$WORK/hermit" "$R/usr/bin/hermit"
ln -sf hermit "$R/usr/bin/cst-agent"

# tcc toolchain
mkdir -p "$R/opt/tcc"
cp -a "$WORK/tcc/." "$R/opt/tcc/"
ln -sf /opt/tcc/bin/tcc "$R/usr/bin/tcc"

# musl runtime + headers that tcc needs at compile time. Without these, tcc
# says "file crt1.o not found" and "include file stdio.h not found" even
# though the compiler binary is fine.
podman run --rm -v "$WORK":/out:z "$IMAGE" sh -euc '
apk add --no-cache musl musl-dev >/dev/null
mkdir -p /out/musl/lib /out/musl/lib64 /out/musl/include
cp -a /usr/lib/crt1.o /usr/lib/crti.o /usr/lib/crtn.o /out/musl/lib/ 2>/dev/null || true
# /usr/lib/libc.so on musl is a symlink to ../../lib/ld-musl-x86_64.so.1.
# Copying it as-is leaves a dangling link inside the image, and tcc then
# links against a libc.so that resolves to nothing: the produced binary is
# unusable even though the compile reported success. Materialise the real
# object at both paths instead of copying the link.
cp -a /lib/ld-musl-*.so.1 /out/musl/lib64/ 2>/dev/null || true
cp -a /lib/ld-musl-*.so.1 /out/musl/lib/libc.so 2>/dev/null || true
cp -a /usr/include/. /out/musl/include/
'
cp -a "$WORK/musl/lib/." "$R/usr/lib/" 2>/dev/null || true
# tcc's compiled-in CONFIG_TCC_CRTPREFIX is /usr/lib/<triplet> (i386-linux-gnu
# on this build), and unlike -L it is NOT changed by -B. The crt objects have
# to be in that exact directory or `tcc -o t t.c` reports "crt1.o not found"
# even though the file is in /usr/lib. Put them at both paths.
mkdir -p "$R/usr/lib/i386-linux-gnu"
cp -a "$WORK/musl/lib/crt1.o" "$WORK/musl/lib/crti.o" "$WORK/musl/lib/crtn.o" \
  "$R/usr/lib/i386-linux-gnu/" 2>/dev/null || true
# musl's interpreter path is /lib/ld-musl-x86_64.so.1 (not /usr/lib), which is
# where the loader looks for a dynamically linked program at exec time.
mkdir -p "$R/lib"
cp -a "$WORK/musl/lib64/." "$R/lib/" 2>/dev/null || true
mkdir -p "$R/usr/include"
cp -a "$WORK/musl/include/." "$R/usr/include/" 2>/dev/null || true

# terminfo. ncurses refuses to start without the compiled description of the
# terminal ("cannot initialize terminal type ($TERM=linux); exiting"), and the
# kernel console and every browser-side termimal emulator need a different
# entry. Copy the two the demo actually uses rather than the whole database.
podman run --rm -v "$WORK":/out:z "$IMAGE" sh -euc '
apk add --no-cache ncurses-terminfo-base >/dev/null
rm -rf /out/terminfo
# Alpine ships the database under /etc/terminfo (not /usr/share/terminfo);
# copying the directory whole is both smaller to write and immune to the
# layout moving again.
cp -a /etc/terminfo /out/terminfo
'
# ncurses searches $TERMINFO, then /etc/terminfo, then /usr/share/terminfo.
# /etc/terminfo is the first path it tries after the env var, so put it there.
mkdir -p "$R/etc"
cp -a "$WORK/terminfo/." "$R/etc/terminfo/"

# ---------------------------------------------------------------- init
# init is a shell that STAYS as pid 1. The page owns the configuration now: it
# collects a provider and API key in a dialog and sends them down the second
# serial port, so this script has to be alive to receive them, (re)start hermit,
# and keep handling window sizes afterwards. exec'ing hermit or waiting on it
# would end the loop and with it the control channel.
cat > "$R/init" <<'INIT'
#!/bin/sh
# This script is pid 1. It never exits: a returning pid 1 panics the kernel.
mount -t proc     proc /proc     2>/dev/null
mount -t sysfs    sysfs /sys     2>/dev/null
mount -t devtmpfs dev  /dev      2>/dev/null
export HOME=/root
export XDG_CONFIG_HOME=/workspace/.config
export PATH=/usr/bin:/bin:/opt/tcc/bin
# xterm-256color: hermit's TUI paints with 38;5/48;5 SGR, which needs a
# 256-colour terminfo entry. The page also translates ncurses' OSC P palette
# writes into the OSC 4 xterm.js understands, so init_color() is not lost.
export TERM="${TERM:-xterm-256color}"
# hermit writes UTF-8 to its stdio; a UTF-8 locale is what makes wcwidth()
# report CJK as two columns wide instead of -1.
export LANG="${LANG:-C.UTF-8}" LC_ALL="${LC_ALL:-C.UTF-8}"

# --- networking -------------------------------------------------------------
# The guest has no real NIC stack. v86's "fetch" relay presents a virtual
# router at 192.168.86.1 whose port 80 turns into a real fetch() in the page,
# so the browser is the TLS terminator and the guest only ever speaks plain
# HTTP to it. Two consequences, both measured (docs/demo-network.md):
#
#   * the base URL must be http:// -- curl sends CONNECT for an https://
#     target, which the relay cannot parse;
#   * the page must upgrade the scheme itself, because letting the API answer
#     the http->https redirect drops the Authorization header (401).
#
# The provider and its base URL now come from the page's dialog, not from this
# script -- see configure(). The URLs still have to be http:// here (curl
# would send CONNECT for https) and the page upgrades them in its relay.
# Lower-case on purpose. libcurl ignores the upper-case HTTP_PROXY spellings --
# a deliberate CGI-safety rule, since a request header can inject env vars --
# so exporting only HTTP_PROXY leaves curl dialling the host directly, which in
# this guest means "curl: Could not resolve hostname". Measured, not assumed.
export http_proxy="http://192.168.86.1:80"
export https_proxy="$http_proxy"
export all_proxy="$http_proxy"
export no_proxy="${no_proxy:-127.0.0.1,localhost}"

# Configure the virtual NIC before hermit starts: no DHCP client in this
# initramfs, and the relay's addresses are fixed. busybox ip is absent from the
# minimal image, so this is the raw ioctl path ifconfig would take.
if command -v ifconfig >/dev/null 2>&1; then
  ifconfig eth0 192.168.86.100 netmask 255.255.255.0 up 2>/dev/null
fi

cd /workspace || cd /

# hermit's stdio is the serial port, not the VGA text console.
#
# This is what makes Chinese work in the terminal. A VGA text cell holds a
# glyph *index* into a 256-entry console font, so a CJK codepoint has nowhere
# to go and the kernel drops it -- typing CJK into the VGA console produced
# nothing at all. ttyS0 is a byte stream with no glyph table, so hermit's own
# UTF-8 reaches the page intact (verified: the bytes for a CJK run arrive
# unchanged in v86's serial0-output-byte callback).
#
# It is also cheaper: ~3.4 KB and ~2 s to hermit's first frame, against
# polling an 80x25 framebuffer every 120 ms, even though v86 crosses the JS
# boundary per byte.

# --- control channel --------------------------------------------------------
# ttyS1 is NOT hermit's stdio. The page sends one line per command:
#
#   W <rows> <cols>                 window size; stty + SIGWINCH
#   P <provider> <base64-key>       inject provider + key, then (re)start hermit
#   D                               boot check: diagnose env + tcc, then P
#   Q                              quit hermit (stay alive, wait for P)
#
# The key is base64 because it can contain spaces and shell metacharacters;
# busybox base64 -d is in the image. Every line is acknowledged on ttyS1 so
# the page can retry anything that fell into the UART FIFO before this loop
# started draining it.
#
# The key is NEVER written to a file. It goes into exactly one process --
# /usr/bin/hermit -- through that process's environment. settings.json only
# pins the provider (no secret), so hermit skips its own first-run picker;
# an older image's credentials file is removed if one is present.

CFG=/workspace/.config/hermit
ROWS=24
COLS=80
HERMIT_PID=
LAST_P=
# Set by the D diagnostic only. Nothing here holds a key.
DIAG_ENV=0
# All state that a new hermit needs. No key is kept here: configure() passes
# it straight into the child's environment and clears its own copy.
PROVIDER=
API_BASE=
MODEL=

configure() {
    provider=$1
    b64=$2
    # Reject anything that is not a plain provider name: it becomes an env var
    # and a settings.json value below.
    case "$provider" in
        ''|*[!a-z0-9-]*) echo "ERR bad provider" >/dev/ttyS1; return 1 ;;
    esac
    key=$(printf '%s' "$b64" | base64 -d 2>/dev/null) || {
        echo "ERR bad key" >/dev/ttyS1; return 1;
    }
    case "$key" in
        ''|*'
'*) echo "ERR bad key" >/dev/ttyS1; return 1 ;;
    esac
    mkdir -p "$CFG" 2>/dev/null
    chmod 700 "$CFG" 2>/dev/null
    # An older image wrote the key here. Remove it rather than merge with it:
    # this demo's contract is key-in-environment, never key-on-disk.
    rm -f "$CFG/credentials" "$CFG/credentials.tmp" 2>/dev/null
    # cst_settings_load() must SUCCEED or hermit still opens its Provider
    # picker on a first boot even with a key (src/tui.c: the picker is gated
    # on settings.json missing). One remembered provider is enough, and it is
    # not a secret.
    printf '{"provider":"%s"}\n' "$provider" > "$CFG/settings.json"

    PROVIDER="$provider"
    # The relay in the page upgrades http -> https itself, so the guest needs
    # the plain-HTTP spelling of the same endpoint. Provider table is in
    # src/models_builtin.json; keep this in sync with it.
    case "$provider" in
        minimax)      API_BASE=http://api.minimax.cn/v1 ; MODEL=MiniMax-M2.7 ;;
        deepseek)     API_BASE=http://api.deepseek.com/v1 ; MODEL=deepseek-flash ;;
        kimi)         API_BASE=http://api.moonshot.ai/v1 ; MODEL=kimi-k3 ;;
        kimi-code)    API_BASE=http://api.kimi.ai/coding/v1 ; MODEL=k3 ;;
        openai)       API_BASE=http://api.openai.com/v1 ; MODEL=gpt-4.1-mini ;;
        gemini)       API_BASE=http://generativelanguage.googleapis.com/v1beta/openai ; MODEL=gemini-3.6-flash ;;
        teamorouter)  API_BASE=http://api.teamorouter.com/v1 ; MODEL= ;;
        tokenhub)     API_BASE=http://tokenhub.tencentmaas.com/v1 ; MODEL=hy3 ;;
        *)            API_BASE=http://api.deepseek.com/v1 ; MODEL=deepseek-flash ;;
    esac
    # HERMIT_API_KEY is the generic fallback in src/main.c; the
    # HERMIT_<key_env> spelling is what cst_creds_resolve() checks first
    # (src/creds.c). Set both so the key survives a provider switch inside the
    # TUI as well as the initial boot. These are shell variables in this
    # function, NOT exported into init's own environment.
    case "$provider" in
        minimax)      KEY_ENV=HERMIT_MINIMAX_API_KEY ;;
        deepseek)     KEY_ENV=HERMIT_DEEPSEEK_API_KEY ;;
        kimi|kimi-code) KEY_ENV=HERMIT_MOONSHOT_API_KEY ;;
        openai)       KEY_ENV=HERMIT_OPENAI_API_KEY ;;
        gemini)       KEY_ENV=HERMIT_GEMINI_API_KEY ;;
        teamorouter)  KEY_ENV=HERMIT_TEAMOROUTER_API_KEY ;;
        tokenhub)     KEY_ENV=HERMIT_TOKENHUB_API_KEY ;;
        *)            KEY_ENV=HERMIT_DEEPSEEK_API_KEY ;;
    esac
    # Pass the key as a positional argument, not a shell assignment: ash keeps
    # assignments made in front of a *function* call in the caller's scope,
    # which would leave the plaintext sitting in pid 1 after the spawn.
    start_hermit "$key" "$KEY_ENV"
    rc=$?
    key=; b64=
    return "$rc"
}

start_hermit() {
    key=$1
    key_env=$2
    [ -n "$HERMIT_PID" ] && kill "$HERMIT_PID" 2>/dev/null
    # reap without blocking: the reader loop has to keep running
    wait "$HERMIT_PID" 2>/dev/null
    stty -F /dev/ttyS0 rows "$ROWS" cols "$COLS" 2>/dev/null
    # env(1) is a busybox applet. Its prefix assignments apply to exactly one
    # child; init (pid 1) and the control loop never hold an exported key.
    # Q or a later P kills this process, so the transient environment dies
    # with it instead of lingering for future children.
    #
    # D <path> (boot check only) replaces hermit with a tiny diagnostic that
    # proves the injected environment is visible to a *child* and that no
    # credentials file exists. It never runs for a real P.
    if [ "$DIAG_ENV" = 1 ]; then
        DIAG_ENV=0
        # Report on ttyS0, which the node boot check captures as serial0.
        # A distinctive marker frame keeps it separate from hermit's TUI.
        echo "=== DIAG START ===" >/dev/ttyS0 2>/dev/null
        env \
            HERMIT_PROVIDER="$PROVIDER" \
            HERMIT_API_BASE="$API_BASE" \
            HERMIT_MODEL="$MODEL" \
            HERMIT_API_KEY="$key" \
            "$key_env=$key" \
            /bin/sh -c '
                printf "ENVKEY %s\n" "${HERMIT_API_KEY:-MISSING}" >/dev/ttyS0
                printf "ENVPROV %s\n" "${HERMIT_PROVIDER:-MISSING}" >/dev/ttyS0
                printf "ENVMODEL %s\n" "${HERMIT_MODEL:-MISSING}" >/dev/ttyS0
                printf "ENVSPEC %s\n" "${HERMIT_DEEPSEEK_API_KEY:-MISSING}" >/dev/ttyS0
                if [ -e /workspace/.config/hermit/credentials ]; then
                    echo "CREDS present" >/dev/ttyS0
                else
                    echo "CREDS absent" >/dev/ttyS0
                fi
                cat > /tmp/tcc-probe.c <<"EOF"
#include <stdio.h>
int main(void) { printf("tcc ok\n"); return 0; }
EOF
                if tcc -o /tmp/tcc-probe /tmp/tcc-probe.c >/tmp/tcc.log 2>&1 &&
                   [ -x /tmp/tcc-probe ]; then
                    echo -n "TCC " >/dev/ttyS0
                    /tmp/tcc-probe >/dev/ttyS0 2>&1 || echo "run-failed" >/dev/ttyS0
                else
                    echo "TCC compile-failed" >/dev/ttyS0
                fi
                cat /tmp/tcc.log >/dev/ttyS0 2>/dev/null
            ' </dev/ttyS0 >/dev/ttyS0 2>&1
        echo "=== DIAG END ===" >/dev/ttyS0 2>/dev/null
    fi
    env \
        HERMIT_PROVIDER="$PROVIDER" \
        HERMIT_API_BASE="$API_BASE" \
        HERMIT_MODEL="$MODEL" \
        HERMIT_API_KEY="$key" \
        "$key_env=$key" \
        /usr/bin/hermit </dev/ttyS0 >/dev/ttyS0 2>&1 &
    HERMIT_PID=$!
    key=
}

# Winsize handling is inline below rather than in a subshell: a subshell forks
# a *copy* of the shell, so HERMIT_PID it sets (and the state configure()
# writes) would never reach this one.
# The kernel gives ttyS0 a default winsize of 80x24 and there is no getty to
# set it. hermit reads it to lay out its panels, so state it explicitly rather
# than relying on a default that differs between kernels.
stty rows 24 cols 80 < /dev/ttyS0 2>/dev/null
stty -F /dev/ttyS1 -echo 2>/dev/null
exec 3</dev/ttyS1
# Ready handshake. -echo is set above, but the tty's own echo of an earlier
# byte can still be queued; send a distinctive line twice so a partial one
# cannot be mistaken for a command ack. The page waits for exactly "READY"
# before it sends anything (in particular before P, which carries the key).
echo READY >/dev/ttyS1 2>/dev/null
sleep 1
echo READY >/dev/ttyS1 2>/dev/null

# There is no pty in this image, so nothing turns a resize into a SIGWINCH --
# that is normally the pty layer's job. W does it explicitly.
while read -r cmd a b <&3; do
    case "$cmd" in
        W)
            case "$a$b" in ''|*[!0-9]*) continue ;; esac
            ROWS=$a; COLS=$b
            stty -F /dev/ttyS0 rows "$ROWS" cols "$COLS" 2>/dev/null || continue
            [ -n "$HERMIT_PID" ] && kill -WINCH "$HERMIT_PID" 2>/dev/null
            echo "W $ROWS $COLS" >/dev/ttyS1 2>/dev/null
            ;;
        D)
            # Diagnostic mode for demo/boot-hermit.mjs: the next P runs a
            # probe instead of hermit so the check can read what a child sees
            # in its environment and whether tcc works. The page never sends D.
            DIAG_ENV=1
            echo "D ok" >/dev/ttyS1 2>/dev/null
            ;;
        P)
            # Idempotent: the page retries a command until it sees the ack,
            # and an ack can be lost to the same FIFO that lost the command.
            # Without this guard a retry would kill and restart hermit.
            # Keep a digest, not the base64 key: pid 1 must not retain the
            # plaintext secret just to recognise a duplicate line. busybox is
            # called directly because the minimal image has no cksum symlink.
            p_tag=$(printf '%s' "$a $b" | busybox cksum 2>/dev/null) ||
                p_tag="$a $b"
            if [ "$p_tag" = "$LAST_P" ]; then
                echo "P $a" >/dev/ttyS1 2>/dev/null
            elif configure "$a" "$b"; then
                LAST_P="$p_tag"
                echo "P $a" >/dev/ttyS1 2>/dev/null
            fi
            ;;
        Q)
            [ -n "$HERMIT_PID" ] && kill "$HERMIT_PID" 2>/dev/null
            HERMIT_PID=
            LAST_P=
            echo "Q ok" >/dev/ttyS1 2>/dev/null
            ;;
    esac
done
# ttyS1 went away; keep pid 1 alive so the kernel does not panic.
while :; do sleep 3600; done
INIT
chmod +x "$R/init"

show "rootfs size"
du -sh "$R"
du -sh "$R/usr/bin/hermit" "$R/opt/tcc" "$R/bin/busybox" 2>/dev/null
find "$R" -type f | wc -l | sed 's/^/files: /'

# ------------------------------------------------------------------- cpio
show "packing initramfs"
( cd "$R" && find . -print0 | cpio --null -o -H newc 2>/dev/null | gzip -9 ) \
  > "$OUT/initramfs.cpio.gz"
ls -la "$OUT/initramfs.cpio.gz"

show "done"
echo "rootfs : $R"
echo "cpio   : $OUT/initramfs.cpio.gz"
