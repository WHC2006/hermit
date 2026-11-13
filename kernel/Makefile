# The demo kernel: a 32-bit x86 kernel that boots under v86's multiboot path.
#
#   make -C kernel          # build kernel/build/kernel.elf
#   make -C kernel run      # boot it in qemu-system-i386 (headless, serial)
#
# No libc and no hosted headers: -ffreestanding plus -nostdlib, so a stray
# <stdio.h> fails at build time rather than at boot.
#
# -m32 is not optional. v86 emulates a Pentium 4-level CPU without long mode
# (Readme.md lists "64-bit extensions" as missing; src/cpu.js and src/rust
# contain no long-mode handling at all), so a 64-bit kernel cannot run there.

CC      ?= gcc
LD      ?= ld
BUILD   := build
CFLAGS  := -m32 -std=c11 -Wall -Wextra -O2 -g \
           -ffreestanding -fno-pic -fno-pie -fno-stack-protector \
           -fno-builtin -mno-red-zone -nostdinc \
           -Iinclude
LDFLAGS := -m elf_i386 -T linker.ld -nostdlib

OBJS := $(BUILD)/boot.o $(BUILD)/kmain.o

.PHONY: all clean run

all: $(BUILD)/kernel.elf

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/%.o: %.S | $(BUILD)
	$(CC) -m32 -c -o $@ $<

$(BUILD)/kernel.elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJS)
	@# The multiboot header has to sit in the first 8192 bytes: v86 scans
	@# only that window (src/cpu.js MULTIBOOT_SEARCH_BYTES).
	@off=$$(od -An -tx4 -v $@ | tr -s ' ' '\n' | grep -n 1badb002 | head -1 | cut -d: -f1); \
	 if [ -z "$$off" ]; then echo "FATAL: no multiboot magic in $@" >&2; exit 1; fi; \
	 byte=$$(( ($$off - 1) * 4 )); \
	 if [ $$byte -ge 8192 ]; then \
	   echo "FATAL: multiboot header at $$byte, v86 only scans 8192" >&2; exit 1; \
	 fi; \
	 echo "kernel.elf: multiboot header at byte $$byte"

run: $(BUILD)/kernel.elf
	qemu-system-i386 -kernel $< -serial stdio -display none -no-reboot

clean:
	rm -rf $(BUILD)
