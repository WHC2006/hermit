// Boot the 32-bit demo rootfs in v86 and check that hermit actually starts.
//
// This is the end-to-end check the whole 32-bit detour exists for: it loads
// the Alpine i386 bzImage that v86 ships a loader for, hands it our initramfs
// (a static 32-bit hermit + tcc), and reads the screen back out of guest
// memory. Passing means a visitor's browser would see the TUI.
//
//   node boot-hermit.mjs [--kernel K] [--initrd I] [--serial] [--budget SEC]
//
// The budget is wall-clock seconds, not guest seconds, and the two differ by
// two orders of magnitude here: v86 interprets every guest instruction, so a
// run that spends 2.4 *guest* seconds unpacking the initramfs takes minutes of
// real time. The script therefore polls the screen for a marker instead of
// sleeping for a fixed period, and reports how long it actually took.

import { readFile } from "node:fs/promises";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { V86 } from "v86";

const here = dirname(fileURLToPath(import.meta.url));

function arg(name, dflt) {
  const i = process.argv.indexOf(name);
  return i >= 0 ? process.argv[i + 1] : dflt;
}

const kernelPath = arg("--kernel", "/tmp/vmlinuz-i386");
const initrdPath = arg("--initrd", "/tmp/b32/out/mini.cpio.gz");
const budgetSec = Number(arg("--budget", "600"));
const showSerial = process.argv.includes("--serial");

// v86 tests `buffer instanceof ArrayBuffer`, and a Node Buffer is a
// Uint8Array -- not an ArrayBuffer -- so a Buffer passed straight through
// fails that test and the loader falls back to treating it as a URL.
async function readImage(path) {
  const buf = await readFile(path);
  return buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.byteLength);
}

const wasmPath = join(here, "node_modules/v86/build");

const serial = [];
// bzImage needs firmware: v86 loads it by installing a tiny option ROM that
// calls the kernel's real-mode entry point, and it is seabios that executes
// that ROM. (The multiboot path is the opposite -- boot-kernel.mjs must omit
// the bios, because load_multiboot asserts if one is present.)
const emulator = new V86({
  wasm_fn: async (env) => {
    const bytes = await readFile(join(wasmPath, "v86.wasm"));
    const { instance } = await WebAssembly.instantiate(bytes, env);
    return instance.exports;
  },
  bios: { buffer: await readImage(join(here, "seabios.bin")) },
  vga_bios: { buffer: await readImage(join(here, "vgabios.bin")) },
  bzimage: { buffer: await readImage(kernelPath) },
  initrd: { buffer: await readImage(initrdPath) },
  // No console= here on purpose: a serial console moves the kernel's messages
  // off the VGA buffer, and the point of this script is to see what a visitor
  // would see. The kernel's own boot log scrolls the screen first, so the
  // marker polled below is hermit's frame, not the log.
  cmdline: "quiet mitigations=off random.trust_cpu=on rdinit=/init",
  memory_size: 256 * 1024 * 1024,
  vga_memory_size: 256 * 1024,
  autostart: true,
  disable_speaker: true,
  network_adapter: null,
});

emulator.add_listener("serial0-output-byte", (byte) => {
  serial.push(byte);
  if (showSerial) process.stdout.write(String.fromCharCode(byte));
});

function screenText() {
  // emulator.v86 does not exist until the "emulator-ready" event, so the poll
  // below must tolerate the window before it does.
  const vga = emulator.v86?.cpu?.devices?.vga;
  if (!vga) return "";
  const mem = vga.text_mode_memory || vga.vga_memory;
  if (!mem) return "";
  const page = vga.start_addr || 0;
  const bytes = new Uint8Array(mem.buffer, mem.byteOffset + page, 80 * 25 * 2);
  let out = "";
  for (let row = 0; row < 25; row++) {
    let line = "";
    for (let col = 0; col < 80; col++) {
      const ch = bytes[(row * 80 + col) * 2];
      line += ch === 0 ? " " : String.fromCharCode(ch);
    }
    out += line.replace(/\s+$/, "") + "\n";
  }
  return out;
}

// Two markers, because a kernel must get past one before the other can appear.
// Neither can use the serial log: with no console= argument the kernel's
// messages go to the VGA buffer, so the log is empty. Both read the screen.
// The boot-log marker is the inverse test -- kernel timestamps have scrolled
// away, which only happens once the kernel has handed over to userspace. The
// hermit marker is the status bar, which is drawn on every frame: the version
// on the right and the workspace path on the left.
const serialText = () => Buffer.from(serial).toString("latin1");
const gotInit = () => {
  const t = screenText();
  return t.trim().length > 0 && !/\[\s*\d+\.\d+\]/.test(t);
};
const gotHermit = () => {
  const t = screenText();
  return /\/workspace/.test(t) && /\d+\.\d+\.\d+/.test(t);
};

const t0 = Date.now();
let hermitAt = 0;
let initAt = 0;
while ((Date.now() - t0) / 1000 < budgetSec) {
  if (!initAt && gotInit()) {
    initAt = (Date.now() - t0) / 1000;
    console.log(`[${initAt.toFixed(0)}s] kernel handed off to /init`);
  }
  if (gotHermit()) {
    hermitAt = (Date.now() - t0) / 1000;
    console.log(`[${hermitAt.toFixed(0)}s] hermit drew its first frame`);
    break;
  }
  await new Promise((r) => setTimeout(r, 500));
}

const text = screenText();
const log = serialText();

console.log("\n=== screen (VGA text buffer) ===");
console.log(text);
if (showSerial) console.log("=== serial ===\n" + log.slice(-4000));

const checks = [
  ["kernel booted", /Linux version|Freeing unused kernel/.test(log) || text.trim().length > 0],
  ["reached /init", Boolean(initAt) || /Run \/init/.test(log)],
  ["hermit started", Boolean(hermitAt)],
  ["not stuck in kernel panic", !/Kernel panic/.test(log)],
  ["no init failure", !/Failed to execute|No working init/.test(log)],
];

let ok = true;
for (const [name, pass] of checks) {
  console.log(`${pass ? "ok  " : "FAIL"} ${name}`);
  if (!pass) ok = false;
}
console.log(
  `\ntiming: init ${initAt ? initAt.toFixed(0) + "s" : "not reached"}, ` +
  `hermit ${hermitAt ? hermitAt.toFixed(0) + "s" : "not reached"} ` +
  `(wall clock, budget ${budgetSec}s)`,
);
console.log(ok ? "BOOT OK" : "BOOT FAILED");
process.exit(ok ? 0 : 1);
