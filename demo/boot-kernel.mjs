// Boot the demo kernel under v86 in Node, headless.
//
// This is the check that matters: qemu booting the kernel proves the kernel is
// well-formed, but v86 is what actually runs in the visitor's browser, and its
// multiboot loader is a reimplementation, not qemu's. If this prints the stage
// 0 lines, the loader and the kernel agree.
//
//   node boot-kernel.mjs [path/to/kernel.elf]
//
// Serial output (COM1) is collected as it arrives and dumped at the end; the
// VGA text buffer is read straight out of guest memory so the run can assert
// on what a visitor would see on screen, not just what went down the wire.

import { readFile } from "node:fs/promises";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { V86 } from "v86";

const kernelPath = process.argv[2] ?? "../hermit/kernel/build/kernel.elf";

// v86 decides how to load an image with `buffer instanceof ArrayBuffer`. A Node
// Buffer is a Uint8Array, not an ArrayBuffer, so passing one straight through
// fails that test and v86 falls back to reading a URL -- which is undefined,
// surfacing as "path argument must be of type string ... Received undefined"
// from deep inside the loader. Hand it a real ArrayBuffer of exactly the file's
// bytes (a Buffer may be a view into a larger pooled allocation).
async function read_image(path) {
  const buf = await readFile(path);
  return buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.byteLength);
}

// Outside a browser there is no document.baseURI, so v86's default wasm
// location ("build/v86.wasm", relative to the page) resolves against the cwd
// and fails. Point it at the copy inside the package instead.
const wasmPath = join(dirname(fileURLToPath(import.meta.url)), "node_modules/v86/build");

const emulator = new V86({
  // No bios option at all: v86's multiboot path asserts if a BIOS is present
  // ("load_multiboot not supported with BIOS"), and passing { url: undefined }
  // is not the same as omitting it -- the loader then tries to read a file
  // named undefined. The multiboot loader installs its own option ROM, so the
  // machine starts with no firmware.
  wasm_fn: async (env) => {
    const bytes = await readFile(join(wasmPath, "v86.wasm"));
    const { instance } = await WebAssembly.instantiate(bytes, env);
    return instance.exports;
  },
  multiboot: { buffer: await read_image(kernelPath) },
  memory_size: 64 * 1024 * 1024,
  vga_memory_size: 128 * 1024,
  autostart: false,
});

let serial = "";
emulator.add_listener("serial0-output-byte", (byte) => {
  serial += String.fromCharCode(byte);
});

// `emulator.v86` (the object holding .cpu and .run) is only assigned once the
// wasm has finished loading, which happens after the constructor returns. Any
// access before "emulator-ready" sees undefined -- including reading guest
// memory to read the screen back.
const ready = new Promise((resolve) => emulator.add_listener("emulator-ready", resolve));

// VGA text mode keeps 80x25 cells at 0xB8000, two bytes each: character then
// attribute. Reading it back is the only way to confirm the kernel painted
// something rather than merely writing to a port v86 accepted.
//
// Three details make a naive read come back blank. vga_memory_write
// (src/vga.js) subtracts the host window base for the selected memory space --
// 0xB8000 for text mode -- so cells are addressed from 0, not from 0xB8000.
// vga_memory_write_text_mode then stores into this.vga_memory, which is that
// device-side buffer and not cpu.mem8. And it is the whole 4-bank buffer, so
// text-mode cells start at offset 0 of it.
function screen() {
  const vga = emulator.v86.cpu.devices.vga;
  // In SVGA modes the text plane is not where the data lives; the caller only
  // asks for the text screen, so say so rather than print the LFB as if it
  // were characters.
  if (vga.svga_enabled) return "(svga mode: text plane not readable this way)";
  const plane = vga.vga_memory;
  let out = "";
  for (let row = 0; row < 25; row++) {
    let line = "";
    for (let col = 0; col < 80; col++) {
      const ch = plane[(row * 80 + col) * 2];
      line += ch >= 32 && ch < 127 ? String.fromCharCode(ch) : " ";
    }
    out += line.replace(/\s+$/, "") + "\n";
  }
  return out;
}

const deadline = Date.now() + 15_000;

await ready;
emulator.run();
const started = true;

// The kernel halts once stage 0 finishes, so poll for its last line rather
// than waiting out the full deadline.
while (Date.now() < deadline) {
  if (serial.includes("stage 0 done")) break;
  await new Promise((r) => setTimeout(r, 200));
}

const ok = serial.includes("multiboot magic ok");

console.log("=== serial (COM1) ===");
console.log(serial.replace(/\n$/, "") || "(nothing)");

console.log("=== VGA text (what the visitor sees) ===");
const vga = screen()
  .split("\n")
  .filter((l) => l.trim())
  .join("\n");
console.log(vga || "(blank)");

console.log("=== verdict ===");
console.log(`emulator started: ${started}`);
console.log(`multiboot handshake: ${ok ? "OK" : "FAILED"}`);
console.log(`vga painted: ${vga.includes("hermit-kernel") ? "OK" : "FAILED"}`);

emulator.stop();

if (!ok) process.exitCode = 1;
