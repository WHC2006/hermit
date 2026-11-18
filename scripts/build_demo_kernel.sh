#!/bin/sh
# Build the demo kernel: a small i386 bzImage with exactly the drivers the
# browser demo needs, all built in.
#
#   scripts/build_demo_kernel.sh [outdir]
#
# Everything runs inside podman on a throwaway image, so nothing is installed on
# the host and the result does not depend on the host's gcc.
#
# Why not a distro kernel: drivers ship as modules, and an initramfs has no
# /lib/modules, so the NIC never appears. Alpine's linux-virt booted the demo
# guest with no eth0 at all for exactly that reason. Building with the drivers
# compiled in removes the problem, and allnoconfig removes everything else: the
# i386 defconfig drags in lockdep, ftrace and friends, each of which costs real
# time when v86 interprets every instruction. Result: 3.1 MB and a 2 s boot,
# against 8.7 MB and 4 s.
#
# Three build-system traps on a modern host gcc (gcc 15+ defaults to -std=c23
# and 6.12's include/linux/stddef.h defines false/true as enum constants):
#
#   1. the kernel proper needs KCFLAGS=-std=gnu11
#   2. efi/libstub is a host program and ignores KCFLAGS -> disable EFI_STUB,
#      or pass HOSTCFLAGS
#   3. boot/compressed rebuilds KBUILD_CFLAGS from scratch, so its Makefile has
#      to be patched directly
#
# -Werror=unterminated-string-initialization also has to be downgraded: gcc 15
# warns on the ACPI signature arrays.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$ROOT/build-demo}"
KVER="${CST_KERNEL_VERSION:-6.12.9}"
# The gcc 15 toolchain lives on the host distro, not in Alpine, so the build
# runs on a Fedora image. Alpine's gcc is too old to hit the traps above.
BUILD_IMAGE="docker.io/library/fedora:latest"

mkdir -p "$OUT"
SNAP="$OUT/kernel-src"
rm -rf "$SNAP"
mkdir -p "$SNAP"

show() { printf '\n=== %s\n' "$*"; }

show "kernel $KVER -> $OUT/bzImage"
podman run --rm -v "$SNAP":/build:z -w /build \
  -e "KVER=$KVER" "$BUILD_IMAGE" sh -euc '
dnf install -y -q gcc make flex bison bc perl elfutils-libelf-devel \
  openssl-devel xz tar findutils diffutils which cpio >/dev/null 2>&1

cd /build
[ -f "linux-$KVER.tar.xz" ] || \
  curl -fsSL --max-time 600 -o "linux-$KVER.tar.xz" \
    "https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$KVER.tar.xz"
[ -d "linux-$KVER" ] || tar xf "linux-$KVER.tar.xz"
cd "linux-$KVER"
make ARCH=x86 mrproper >/dev/null

# allnoconfig, then switch on exactly what the demo needs.
make ARCH=x86 allnoconfig >/dev/null
cfg() { ./scripts/config --file .config "$@"; }
cfg --enable 64BIT --disable 64BIT
cfg --enable X86_32 --enable X86 --enable PCI --enable PCI_MSI
cfg --enable BLK_DEV_INITRD --enable RD_GZIP --enable RD_XZ
cfg --enable BINFMT_ELF --enable BINFMT_SCRIPT
cfg --enable PRINTK --enable TTY --enable VT --enable VT_CONSOLE
cfg --enable VGA_CONSOLE --enable HW_CONSOLE
cfg --enable PROC_FS --enable SYSFS --enable TMPFS --enable DEVTMPFS --enable DEVTMPFS_MOUNT
cfg --enable SERIAL_8250 --enable SERIAL_8250_CONSOLE
# Networking: the demo reaches the world through v86s fetch relay, so the guest
# needs a NIC and a TCP/IP stack -- but no wireless, no IPv6 tunnels.
cfg --enable NET --enable INET --enable UNIX --enable NETDEVICES --enable NET_CORE
cfg --enable NE2K_PCI
cfg --enable VIRTIO --enable VIRTIO_MENU --enable VIRTIO_PCI --enable VIRTIO_NET
cfg --enable E1000
# Keyboard. Without SERIO + KEYBOARD_ATKBD the PS/2 controller has no driver,
# IRQ 1 is never handled, and every keystroke the page sends is dropped -- the
# guest looks frozen rather than disconnected.
cfg --enable INPUT --enable INPUT_KEYBOARD --enable KEYBOARD_ATKBD
cfg --enable SERIO --enable SERIO_I8042 --enable SERIO_LIBPS2
# No modules: everything must be in the image, since the initramfs carries no
# /lib/modules.
cfg --disable MODULES
cfg --set-str LOCALVERSION "-hermit"
cfg --disable DEBUG_KERNEL --disable FTRACE --disable LOCKDEP \
  --disable KALLSYMS_ALL --disable DEBUG_INFO --disable EFI_STUB
make ARCH=x86 olddefconfig >/dev/null

grep -E "^CONFIG_(X86_32|NE2K_PCI|VIRTIO_NET|E1000|KEYBOARD_ATKBD|SERIO_I8042|VIRTIO_CONSOLE|MODULES)=" .config | sort

# Trap 1: gcc 15 defaults to -std=c23; 6.12 defines false/true as enums.
export KCFLAGS="-std=gnu11 -Wno-error=unterminated-string-initialization"
export HOSTCFLAGS="-std=gnu11"
# Trap 3: boot/compressed rebuilds KBUILD_CFLAGS and drops the top-level one.
sed -i "s|^KBUILD_CFLAGS := -m\$(BITS) -O2 \$(CLANG_FLAGS)\$|KBUILD_CFLAGS := -m\$(BITS) -O2 \$(CLANG_FLAGS) -std=gnu11|" \
  arch/x86/boot/compressed/Makefile

if ! make ARCH=x86 -j"$(nproc)" bzImage > /build/kernel.log 2>&1; then
  grep -E "error:" /build/kernel.log | head -10 || true
  echo "build failed; full log at build/kernel.log" >&2
  exit 1
fi
grep -E "error:" /build/kernel.log | head -5 || true
cp arch/x86/boot/bzImage /build/bzImage
ls -l /build/bzImage
'

cp "$SNAP/bzImage" "$OUT/bzImage"
show "done"
echo "bzImage : $OUT/bzImage ($(wc -c < "$OUT/bzImage") bytes)"
echo
echo "The browser demo also needs virtio-console for the optional byte-stream"
echo "channel. Add these and rebuild if a design needs /dev/hvc1:"
echo "  cfg --enable VIRTIO_CONSOLE --enable HVC_DRIVER --enable UNIX"
echo "They cost about 100 KB and are not needed for the http relay."
