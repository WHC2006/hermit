// Boot the 32-bit demo rootfs in v86 and check that hermit actually starts.
//
// This is the end-to-end check the whole 32-bit detour exists for: it loads
// the i386 bzImage that v86 ships a loader for, hands it our initramfs (a
// static 32-bit hermit + tcc), and reads hermit's own output back out of the
// serial port. Passing means a visitor's browser would see the TUI.
//
//   node boot-hermit.mjs [--kernel K] [--initrd I] [--serial] [--budget SEC]
//
// The budget is wall-clock seconds, not guest seconds, and the two differ by
// two orders of magnitude here: v86 interprets every guest instruction, so a
// run that spends 2.4 *guest* seconds unpacking the initramfs takes minutes of
// real time. The script therefore polls for a marker instead of sleeping for a
// fixed period, and reports how long it actually took.
//
// Serial, not the VGA buffer. This used to mirror 0xB8000, which was correct
// while hermit ran on the kernel console -- and which silently reported an
// empty screen the moment init moved hermit's stdio to ttyS0, because the VGA
// buffer then holds nothing but whatever the kernel printed before quiet took
// effect. A check that reads the wrong channel does not fail, it just stops
// meaning anything.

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

const serial0 = [];
const serial1 = [];
const dec0 = new TextDecoder("utf-8");
let out0 = "";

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
  // console=ttyS0 to match the page. `quiet` matters: the kernel's boot log is
  // tens of thousands of bytes and v86 crosses the JS boundary per byte, so
  // without it this poll spends its whole budget on printk.
  cmdline: "console=ttyS0 quiet mitigations=off random.trust_cpu=on rdinit=/init",
  memory_size: 256 * 1024 * 1024,
  vga_memory_size: 256 * 1024,
  autostart: true,
  disable_speaker: true,
  network_adapter: null,
  // The page opens a second port to push window sizes; without it the guest's
  // reader exits immediately and the resize half of this check cannot run.
  uart1: true,
});

emulator.add_listener("serial0-output-byte", (byte) => {
  serial0.push(byte);
  const text = dec0.decode(Uint8Array.of(byte), { stream: true });
  if (!text) return;
  out0 += text;
  if (showSerial) process.stdout.write(text);
});
emulator.add_listener("serial1-output-byte", (byte) => serial1.push(byte));

// hermit's output is ANSI escapes plus text. Strip the escapes for the marker
// tests and keep the raw stream for the cursor-position measurement below --
// CUP is how ncurses says where it is about to draw, which is the only direct
// read of the screen size the guest believes it has.
const stripAnsi = (s) =>
  s.replace(/\x1b\[[0-9;?]*[ -/]*[@-~]/g, "").replace(/\x1b[()][A-Z0-9]/g, "").replace(/\x1b[=>]/g, "");

function cupExtent(chunk) {
  let rows = 0, cols = 0;
  for (const m of chunk.matchAll(/\x1b\[(\d+);(\d+)H/g)) {
    rows = Math.max(rows, Number(m[1]));
    cols = Math.max(cols, Number(m[2]));
  }
  return [rows, cols];
}

// The hermit marker is its footer: the workspace path on the left and the
// version on the right, drawn on every frame once the TUI is up.
const gotHermit = () => {
  const t = stripAnsi(out0);
  return /\/workspace/.test(t) && /\d+\.\d+\.\d+/.test(t);
};
// A panic is the failure this check exists to catch, and it is the one thing
// that still reaches the serial port with `quiet`.
const panicked = () => /Kernel panic|Failed to execute|No working init/.test(stripAnsi(out0));

const t0 = Date.now();
let hermitAt = 0;
while ((Date.now() - t0) / 1000 < budgetSec) {
  if (panicked()) break;
  if (gotHermit()) {
    hermitAt = (Date.now() - t0) / 1000;
    console.log(`[${hermitAt.toFixed(0)}s] hermit drew its first frame`);
    break;
  }
  await new Promise((r) => setTimeout(r, 500));
}

// ---- resize ---------------------------------------------------------------
// init starts the guest at 80x24. Push a different size down ttyS1 the way the
// page does and require two things: the guest acknowledges exactly that size,
// and hermit then draws outside the 80x24 box it started in. Both, because the
// ack alone would pass even if stty-and-SIGWINCH did nothing.
const WANT = "40 100";
let resized = null;
if (hermitAt && !panicked()) {
  const before = cupExtent(out0);
  const mark0 = out0.length;
  const mark1 = serial1.length;
  emulator.serial_send_bytes(1, [...Buffer.from(WANT + "\n")]);
  const t1 = Date.now();
  let ack = "";
  while ((Date.now() - t1) / 1000 < 60) {
    ack = Buffer.from(serial1.slice(mark1)).toString("latin1").trim();
    if (ack === WANT) break;
    if (Date.now() - t1 > 8000) emulator.serial_send_bytes(1, [...Buffer.from(WANT + "\n")]);
    await new Promise((r) => setTimeout(r, 300));
  }
  await new Promise((r) => setTimeout(r, 4000));
  const after = cupExtent(out0.slice(mark0));
  resized = { ack, before, after };
  console.log(
    `resize ${WANT}: ack=${JSON.stringify(ack)} ` +
    `CUP ${before.join("x")} -> ${after.join("x")}`,
  );
}

const text = stripAnsi(out0);
console.log("\n=== serial (hermit's screen) ===");
console.log(text.slice(-3000) || "(nothing)");

const checks = [
  ["hermit started", Boolean(hermitAt)],
  ["not stuck in kernel panic", !panicked()],
  ["TUI drew a footer", /ctrl\+p|commands/.test(text)],
  ["guest acknowledged the window size", Boolean(resized && resized.ack === WANT)],
  ["guest re-laid out at the new size", Boolean(resized && resized.after[0] > 24)],
];

let ok = true;
for (const [name, pass] of checks) {
  console.log(`${pass ? "ok  " : "FAIL"} ${name}`);
  if (!pass) ok = false;
}
console.log(
  `\ntiming: hermit ${hermitAt ? hermitAt.toFixed(0) + "s" : "not reached"} ` +
  `(wall clock, budget ${budgetSec}s)`,
);
console.log(ok ? "BOOT OK" : "BOOT FAILED");
process.exit(ok ? 0 : 1);
