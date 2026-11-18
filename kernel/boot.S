/* Multiboot entry point.
 *
 * Why multiboot and not bzImage: a bzImage has to carry a fake Linux boot
 * header and a setup stub that decompresses the payload, and v86 only accepts
 * one if that header passes its protocol checks (src/kernel.js). The multiboot
 * path (src/cpu.js, load_multiboot_option_rom) is far smaller: it scans the
 * first 8192 bytes for the magic below, loads PT_LOAD segments at their
 * physical address with paging off, and jumps to e_entry. Nothing has to
 * pretend to be Linux.
 *
 * v86 picks the ELF branch when the file starts with the ELF magic and the
 * header's ADDRESS bit is clear, so the header below sets only bits 0 and 1.
 */
.section .multiboot, "a"
.align 4
.globl multiboot_header
multiboot_header:
    .long 0x1BADB002                            /* magic */
    .long 0x00000003                            /* bit0: modules page-aligned
                                                 * bit1: supply a memory map */
    .long -(0x1BADB002 + 0x00000003)            /* checksum */

.section .text
.globl _start
.type _start, @function
_start:
    cli
    /* No bootloader left a stack we can trust, so the kernel owns one: it
     * lives in .bss, which the ELF loader zeroes by way of memsz > filesz. */
    movl $stack_top, %esp
    movl %esp, %ebp

    /* The multiboot ABI passes the magic in eax and the info pointer in ebx.
     * Forward both: a kernel that ignores a failed magic cannot report why it
     * came up without memory. */
    pushl %ebx
    pushl %eax
    call kmain

    /* kmain halts, but a stray return must not run off into whatever the
     * linker put next. */
1:  cli
    hlt
    jmp 1b

.section .bss
.align 16
stack_bottom:
    .skip 16384
stack_top:
