/* Links the kernel at 1 MiB, the conventional load address once the first
 * megabyte (IVT, BDA, VGA, option ROMs) is out of the way.
 *
 * .multiboot is placed first and inside the first PT_LOAD so the header lands
 * in the low part of the file where v86 scans for it. v86 looks at the first
 * 8192 bytes; a 1 MiB load address puts the segment at file offset 0x1000,
 * comfortably inside that window.
 *
 * p_vaddr == p_paddr throughout: paging is off at entry, so a separate virtual
 * mapping would only be a lie the loader cannot undo.
 */
ENTRY(_start)
SECTIONS
{
    . = 1M;

    .text : ALIGN(4)
    {
        *(.multiboot)
        *(.text*)
    }

    .rodata : ALIGN(4)
    {
        *(.rodata*)
    }

    .data : ALIGN(4)
    {
        *(.data*)
    }

    .bss : ALIGN(16)
    {
        *(COMMON)
        *(.bss*)
    }

    _kernel_end = .;
}
