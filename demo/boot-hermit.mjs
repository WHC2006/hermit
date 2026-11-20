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
// empty screen the moment init moved hermit's stdio to ttyS0.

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

let out0 = "";
let ackText = "";
const dec0 = new TextDecoder("utf-8");
const dec1 = new TextDecoder("utf-8");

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
  // tens of thousands of bytes and v86 crosses the JS boundary per byte.
  cmdline: "console=ttyS0 quiet mitigations=off random.trust_cpu=on rdinit=/init",
  memory_size: 256 * 1024 * 1024,
  vga_memory_size: 256 * 1024,
  autostart: true,
  disable_speaker: true,
  network_adapter: null,
  // Second port: init is pid 1 and reads its commands from this one.
  uart1: true,
});

emulator.add_listener("serial0-output-byte", (byte) => {
  const text = dec0.decode(Uint8Array.of(byte), { stream: true });
  if (!text) return;
  out0 += text;
  if (showSerial) process.stdout.write(text);
});
emulator.add_listener("serial1-output-byte", (byte) => {
  ackText += dec1.decode(Uint8Array.of(byte), { stream: true });
});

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

const sendCtl = (line) =>
  emulator.serial_send_bytes(1, [...Buffer.from(line + "\n")]);
async function waitForAck(want, ms = 30000) {
  const t = Date.now();
  while (Date.now() - t < ms) {
    if (ackText.split("\n").some((l) => l.trim() === want)) return true;
    await new Promise((r) => setTimeout(r, 200));
  }
  return false;
}

// init is pid 1 and does NOT start hermit until it receives a P line. Wait for
// READY (which also means -echo is in place), then configure a dummy key: no
// network is used by this check, but hermit needs a key to skip its own prompt.
const WANT_W = "W 40 100";
const DIAG_KEY = "boot-check-key";
const WANT_P = "P deepseek " + Buffer.from(DIAG_KEY).toString("base64");
let ready = false, configAck = false, sizeAck = false, diagAck = false;

const t0 = Date.now();
// The reader can start before or after we begin polling, so resend both READY
// waiters harmlessly: init idempotently acks a repeated P.
while ((Date.now() - t0) / 1000 < 60) {
  if (ackText.split("\n").some((l) => l.trim() === "READY")) { ready = true; break; }
  await new Promise((r) => setTimeout(r, 200));
}
if (ready) {
  sendCtl(WANT_W);
  // D makes the next P additionally print a diagnostic frame on serial0:
  // what a child sees in its environment, whether a credentials file exists,
  // and whether tcc can compile AND run a C program in this i386 guest.
  // It is one-shot, so the same P still starts hermit afterwards.
  sendCtl("D");
  diagAck = await waitForAck("D ok");
  sendCtl(WANT_P);
  sizeAck = await waitForAck(WANT_W);
  configAck = await waitForAck("P deepseek");
}

let hermitAt = 0;
while ((Date.now() - t0) / 1000 < budgetSec) {
  if (/Kernel panic|Failed to execute|No working init/.test(stripAnsi(out0))) break;
  const t = stripAnsi(out0);
  if (/\/workspace/.test(t) && /\d+\.\d+\.\d+/.test(t)) {
    hermitAt = (Date.now() - t0) / 1000;
    console.log(`[${hermitAt.toFixed(0)}s] hermit drew its first frame`);
    break;
  }
  await new Promise((r) => setTimeout(r, 400));
}

// Require that hermit drew outside the 80x24 box init starts at. Use the
// COLUMN extent, not the row extent: the home screen centres a short block
// and never draws near the bottom of a 40-row screen, so CUP rows stay ~24
// even when the winsize is correct. Columns do stretch to the full width.
const extent = cupExtent(out0);
console.log(`CUP extent: ${extent.join("x")}`);

const text = stripAnsi(out0);
// The diagnostic frame is plain ASCII on ttyS0, before hermit's first frame.
const diag = (text.match(/=== DIAG START ===([\s\S]*?)=== DIAG END ===/) || [])[1] || "";
const diagLine = (prefix) =>
  (diag.match(new RegExp("^" + prefix + " (.*)$", "m")) || [])[1] || "";
const checks = [
  ["init announced READY (pid 1 control channel)", ready],
  ["guest acknowledged the diagnostic request", diagAck],
  ["guest acknowledged the window size", sizeAck],
  ["guest acknowledged the provider + key", configAck],
  ["key reached hermit via the environment", diagLine("ENVKEY") === DIAG_KEY],
  ["provider env was injected", diagLine("ENVPROV") === "deepseek"],
  ["model env was injected", diagLine("ENVMODEL") === "deepseek-flash"],
  ["provider-specific key env was injected", diagLine("ENVSPEC") === DIAG_KEY],
  ["no credentials file was written", diagLine("CREDS") === "absent"],
  ["tcc compiled and ran a C program", /^TCC tcc ok$/m.test(diag)],
  ["hermit started", Boolean(hermitAt)],
  ["not stuck in kernel panic", !/Kernel panic|Failed to execute|No working init/.test(text)],
  ["TUI drew a footer", /ctrl\+p|commands/.test(text)],
  ["guest re-laid out at the new size", extent[1] > 70],
  // No key in the ack stream: ttyS1 must have -echo before P is sent.
  ["key was not echoed on the control channel", !ackText.includes(WANT_P)],
];

console.log("\n=== diagnostic (serial0) ===");
console.log(diag.trim() || "(missing)");
console.log("\n=== serial (hermit's screen) ===");
console.log(text.slice(-2000) || "(nothing)");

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
