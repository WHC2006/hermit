/* kmain: the first code that runs as C, and for now the whole kernel.
 *
 * Stage 0 of the browser demo: prove that v86's multiboot path loads this
 * image, that the magic arrived, and that output works two ways at once --
 * COM1 for a headless check and the VGA text buffer for what a visitor sees.
 *
 * Deliberately freestanding: no libc, no malloc, no stdio. Everything here is
 * a port write or a store to 0xB8000, which is all a kernel needs to report
 * that it woke up.
 */

#include <stddef.h>
#include <stdint.h>

#define COM1 0x3F8
#define VGA_COLS 80
#define VGA_ROWS 25
#define VGA_ATTR 0x0F /* white on black */
#define VGA_MEM ((volatile uint16_t *)0xB8000)

/* ---------- serial ---------- */

static inline void outb(uint16_t port, uint8_t v) {
  __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
  uint8_t v;
  __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}

static void serial_init(void) {
  outb(COM1 + 1, 0x00); /* no interrupts: this kernel has no IDT yet */
  outb(COM1 + 3, 0x80); /* DLAB on */
  outb(COM1 + 0, 0x01); /* divisor 1 = 115200 baud */
  outb(COM1 + 1, 0x00);
  outb(COM1 + 3, 0x03); /* 8N1, DLAB off */
  outb(COM1 + 2, 0xC7); /* FIFO on, cleared, 14-byte threshold */
  outb(COM1 + 4, 0x0B); /* IRQs off, RTS/DSR set */
}

static void serial_putc(char c) {
  /* Wait for the transmit holding register to drain. A guest that writes
   * before the UART is ready silently drops the byte, and the first line is
   * exactly the one worth reading. */
  while (!(inb(COM1 + 5) & 0x20)) {
  }
  outb(COM1, (uint8_t)c);
}

/* ---------- vga text ---------- */

static int g_row, g_col;

static void vga_putc(char c) {
  if (c == '\n') {
    g_col = 0;
    if (++g_row >= VGA_ROWS)
      g_row = 0;
    return;
  }
  VGA_MEM[g_row * VGA_COLS + g_col] = (uint16_t)(VGA_ATTR << 8) | (uint8_t)c;
  if (++g_col >= VGA_COLS) {
    g_col = 0;
    if (++g_row >= VGA_ROWS)
      g_row = 0;
  }
}

/* ---------- shared formatting ---------- */

static void putc(char c) {
  serial_putc(c);
  vga_putc(c);
}

static void puts_(const char *s) {
  while (*s)
    putc(*s++);
}

static void put_u32(uint32_t v) {
  char buf[11];
  int i = 0;
  if (v == 0) {
    putc('0');
    return;
  }
  while (v) {
    buf[i++] = (char)('0' + v % 10);
    v /= 10;
  }
  while (i--)
    putc(buf[i]);
}

static void put_hex(uint32_t v) {
  static const char d[] = "0123456789abcdef";
  puts_("0x");
  for (int shift = 28; shift >= 0; shift -= 4)
    putc(d[(v >> shift) & 0xF]);
}

static void halt(void) {
  for (;;)
    __asm__ volatile("cli; hlt");
}

/* The multiboot info structure, as far as this stage reads it. Field offsets
 * come from the spec; only flags/mem_lower/mem_upper are touched. */
typedef struct {
  uint32_t flags;
  uint32_t mem_lower;
  uint32_t mem_upper;
} mb_info_t;

void kmain(uint32_t magic, uint32_t info_addr) {
  serial_init();
  g_row = 0;
  g_col = 0;

  puts_("hermit-kernel: alive\n");

  /* 0x2BADB002 is what a multiboot loader must leave in eax. If it is
   * anything else the info pointer is not trustworthy, so stop rather than
   * dereference garbage. */
  if (magic != 0x2BADB002) {
    puts_("bad multiboot magic: ");
    put_hex(magic);
    puts_("\n");
    halt();
  }
  puts_("multiboot magic ok\n");

  const mb_info_t *mb = (const mb_info_t *)info_addr;
  puts_("info at ");
  put_hex(info_addr);
  puts_("\nflags ");
  put_hex(mb->flags);
  puts_("\n");

  if (mb->flags & 0x1) {
    puts_("mem_lower ");
    put_u32(mb->mem_lower);
    puts_(" KiB\nmem_upper ");
    put_u32(mb->mem_upper);
    puts_(" KiB\n");
  }

  puts_("hermit-kernel: stage 0 done\n");
  halt();
}
