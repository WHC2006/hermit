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
         ifconfig; do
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
# init execs hermit directly: no login prompt, no agetty, no boot log to
# scroll through. The visitor's first frame is the TUI.
cat > "$R/init" <<'INIT'
#!/bin/sh
# Mount the pseudo-filesystems the engine touches, then hand the console to
# hermit. exec (not fork) so signals reach it and there is no extra process.
mount -t proc     proc /proc     2>/dev/null
mount -t sysfs    sysfs /sys     2>/dev/null
mount -t devtmpfs dev  /dev      2>/dev/null
export HOME=/root
export XDG_CONFIG_HOME=/workspace/.config
export PATH=/usr/bin:/bin:/opt/tcc/bin
# The browser talks to this through xterm.js, which advertises xterm-256color;
# the kernel console (a local qemu check) needs "linux". Honour what the
# emulator passed in, and fall back to the console entry when there is none.
export TERM="${TERM:-linux}"
export HERMIT_API_KEY="${HERMIT_API_KEY:-}"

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
# Without that upgrade the requests still leave the guest, they just come back
# 401, so this is safe to leave on even when the page does not implement it.
export HERMIT_API_BASE="http://api.deepseek.com/v1"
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
clear 2>/dev/null
exec /usr/bin/hermit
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
