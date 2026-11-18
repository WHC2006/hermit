# Giving the browser demo a network

The demo runs hermit inside v86: a 32-bit Linux with a 2.9 MB kernel. Anything
hermit's networking needs must either live in that kernel or be handed to it by
the page. This document records what was measured, because three plausible
designs turned out to be wrong and the surviving one needed a fix that is not
obvious from v86's documentation.

## What v86 gives you

v86 has a virtio-console device with four ports. Port 0 is the terminal; ports
1-3 are free, and the browser API exposes them as raw bytes:

```js
emu.add_listener("virtio-console1-output-bytes", (u8) => { /* guest -> page */ });
emu.bus.send("virtio-console1-input-bytes", new Uint8Array([...]));  // page -> guest
```

The kernel needs `CONFIG_VIRTIO_CONSOLE=y` and `CONFIG_HVC_DRIVER=y` (both were
off in the demo kernel until this was tried). With those on the guest gets
`/dev/hvc1`..`/dev/hvc3` and `/dev/vport0p1`..`/dev/vport0p3`.

### Two things that are easy to get wrong

**The byte-stream device is `/dev/hvc1`, not `/dev/vport0p1`.** Opening
`/dev/vport0p1` returns `-ENXIO`. `drivers/char/virtio_console.c` says why:

```c
/* Don't allow opening of console port devices -- that's done via /dev/hvc */
if (is_console_port(port)) {
        ret = -ENXIO;
```

and v86 marks *every* port as a console port: its `VIRTIO_CONSOLE_PORT_READY`
handler loops over all ports sending `VIRTIO_CONSOLE_CONSOLE_PORT`. So
`vport0pN` stays permanently reserved and `hvcN` is the channel.

**The channel is a tty and mangles bytes.** `0x03` (INTR), `0x11` (XON) and
`0x0d` (CRNL) are rewritten under the default termios; only after a
`cfmakeraw`-equivalent `TCSETS` does it carry arbitrary bytes. Verified by
round-tripping all 256 byte values: identical.

## Measured numbers

Guest clock, v86 in Chromium-in-podman, 128 MB guest RAM:

| what | result |
| --- | --- |
| one-byte round trip | **250 us** (160 samples) |
| 4 KiB downlink | 9.0 ms |
| 64 KiB downlink | 39.7 ms (1.6 MiB/s) |
| 64 KiB uplink | 12.0 ms (5.3 MiB/s) |
| 0x00..0xff transparency | identical |
| guest CPU vs host CPU | **45x slower** (47.7 ms vs 1.05 ms) |

250 us is fast enough for a handshake. The 45x is why terminating TLS inside
the guest is expensive: every record pays it, not just the handshake.

## Three network designs

### 1. SOCKS5 into the page -- dead end

hermit's libcurl is built with SOCKS5 (`socks5h` is in the binary). But after
`CONNECT host:443` the page would have to carry **opaque TLS bytes**, and the
browser has no raw TCP or TLS API -- `window.fetch` speaks HTTP only.

### 2. Real TCP relay (WISP) -- works, heavy

WISP tunnels TCP over a WebSocket to a server that opens the real socket, so TLS
runs in the guest. Needs a server-side WebSocket relay, and the 45x lands on
every TLS record. Not chosen.

### 3. HTTP proxy into `fetch()` -- chosen, with one fix

v86 ships this: `net_device: { relay_url: "fetch" }` gives the guest a fake
router at `192.168.86.1` whose port-80 connections become real `fetch()` calls
in the page (`src/browser/fetch_network.js`). Configured statically in the
guest with `SIOCSIFADDR` / `SIOCSIFNETMASK` / `SIOCSIFFLAGS` on `eth0`, hermit
only needs `HTTP_PROXY=192.168.86.1:80`.

**But pointing hermit at the real API through it does not work**, for a reason
that has nothing to do with v86:

- curl sends absolute-URI requests only for **`http://`** targets. For an
  `https://` target it sends `CONNECT api.deepseek.com:443` (measured against a
  local listener), and the adapter parses a request line, not `CONNECT`.
- So the base URL has to be `http://`. Then the API answers `301` to https,
  the adapter follows it with a native fetch, and **the redirect drops
  `Authorization`**: same key, `http` gives `401 Authentication Fails
  (governor)`, `https` gives `200 PONG`.

The fix is one line of page code. `FetchNetworkAdapter.fetch` is a property, so
the page can become the TLS terminator itself:

```js
adapter.fetch = async (url, opts) =>
    fetch(url.replace(/^http:\/\//, "https://"),
          { method: opts.method, headers: opts.headers, body: opts.body });
```

Method, body and headers come from the guest unchanged; only the scheme is
rewritten, and no redirect is involved, so the header survives.

Verified end to end with a real key: guest sends a 69-byte POST to
`https://api.deepseek.com/chat/completions`, the page's fetch runs it, and the
guest receives a genuine completion:

```
--- what the guest received ---
HTTP/1.1 200 OK
content-type: application/json
x-fetch-resp-url: https://api.deepseek.com/chat/completions
x-was-fetch-redirected: false

{"id":"5d8d4ae4-5360-4121-8d01-86004...
```

Not one TLS record crossed the emulator.

### The response body arrives CR-doubled

The head terminates with `CR CR LF`, not `CR LF`. `fake_network.js` uses a
`TextEncoder`-like conversion whose newline handling adds the extra CR. Harmless
for libcurl (it tolerates the extra character, as the 200 above shows), but any
code that string-matches on `\r\n\r\n` must expect `\r\r\n\r\r\n`.

### CORS is not an obstacle

This was the assumed blocker and it is not one. `api.deepseek.com` echoes **any**
Origin, with credentials allowed:

```
Origin: https://evil.example        -> access-control-allow-origin: https://evil.example
Origin: http://localhost:8000       -> access-control-allow-origin: http://localhost:8000
Origin: http://hermit.whcself.xyz   -> access-control-allow-origin: http://hermit.whcself.xyz
```

So no server-side CORS forwarder is needed for DeepSeek. That removes a whole
work item, but it also means the API key is used from the visitor's browser --
say so in the UI.

## Three traps between "wired up" and "working"

Each of these produced a misleading error, so they are worth recording
separately from the design above.

### libcurl reads only lower-case proxy variables

Exporting `HTTP_PROXY` alone leaves curl dialling the host directly. In this
guest there is no resolver, so hermit reports `curl: Could not resolve
hostname` -- which looks like a DNS or NIC problem and is neither. curl
deliberately ignores the upper-case spellings (a CGI-safety rule: a request
header must not be able to inject `HTTP_PROXY`). Export `http_proxy`,
`https_proxy` and `all_proxy` in lower case; verified by watching the relay.

### hermit's API_BASE env var is HERMIT_API_BASE, not API_BASE

`hermit_getenv()` prefixes its argument, so `hermit_getenv("API_BASE")` reads
`HERMIT_API_BASE` then `CST_API_BASE`. `export API_BASE=...` is silently
ignored and the provider table's https URL is used instead.

### https base URLs reach the relay as CONNECT, and CONNECT is not fixable here

The provider table stores `https://` URLs, and for an https target curl sends
`CONNECT host:443` rather than an absolute-URI request. `fetch()` rejects the
CONNECT method outright (`'CONNECT' HTTP method is unsupported`), and the
relay's handler only accepts port-80 connections, so the request surfaces as
hermit's `curl: Could not connect to server`.

Measured state: the request does reach the relay (six CONNECT attempts, one per
retry), which proves the proxy wiring is correct and the remaining problem is
only the request form. An `http://` base URL does produce a clean absolute-URI
request that the relay parses end to end -- the earlier 200 with a real
completion was obtained that way. What is not solved is making hermit use the
http base when a provider is selected, since the selection rewrites the base
from the provider table. The two candidate fixes are to keep the selected
provider but override its base (a `--api-base` flag after selection), or to
implement CONNECT tunnelling in the page -- the latter needs a real TCP relay,
which is design 2 above and brings the 45x TLS penalty back.

## What the demo ships (current state)

The historical sections above record designs that were tried; the CONNECT and
base-URL problems they describe are solved in the running demo. The shipped
shape is:

```
browser page --XHR/CORS--> COS (v86.wasm, bios, bzimage, initrd)
      |
      +-- V86 (serial0 = terminal, serial1 = control)
            |
            +-- init (/bin/sh, pid 1) waits for P on ttyS1
                  |
                  +-- env HERMIT_* /usr/bin/hermit   (key in process env only)
                        |
                        +-- HTTP_PROXY --> v86 fetch relay --> adapter.fetch
                                                            -> https API
```

- Big boot images are served from Tencent COS
  (`whctc-1341736153`, `ap-chengdu`), under a version prefix that is the
  initramfs sha256 prefix. With CORS `GET/HEAD` from the page origin and
  `Cache-Control: public, max-age=31536000, immutable`. Cold boot to the first
  TUI frame dropped from ~20 s on the origin server to ~3 s on desktop.
  Small assets (page, xterm, libv86, fonts) stay same-origin.
- The page rewrites the guest's `http://` base URL to `https://` inside
  `adapter.fetch`, so the Authorization header is not dropped by a redirect and
  TLS terminates in the browser, not the 45x-slower guest.
- **TokenHub / maas is an exception.** Its `POST` responses carry
  `Access-Control-Allow-Origin: *`, but its gateway answers the CORS preflight
  (`OPTIONS`) with `405` and no CORS headers, so any cross-origin request
  carrying the visitor's `Authorization` header is blocked at the preflight
  (DeepSeek answers preflight correctly; maas does not). Passing the key in a
  query/body does not help -- maas requires the `Authorization` header. The page
  therefore rewrites `tokenhub.tencentmaas.com/v1/*` to the same-origin path
  `/th/v1/*`; the site's nginx `/th/` location forwards it to maas with the
  header passed through in memory (`access_log off`, no key on disk, no stored
  credential). Same-origin requests need no preflight. Verified end to end:
  `17*23 -> 391` with `hy3 · tokenhub`, both `/th/v1/models` and
  `/th/v1/chat/completions` carrying `Authorization`, zero direct maas fetches.
- `/init` is a shell that stays as pid 1. It never starts hermit on its own:
  the page's dialog sends `P <provider> <base64-key>` over the second UART
  after init announces `READY` (which also means `-echo` is set, so the key is
  not echoed). `W <rows> <cols>` does `stty` + `SIGWINCH`, `Q` stops hermit.
  Commands are acked and retried because the UART FIFO drops early bytes.
- **The key is never written to a file.** `P` writes only
  `settings.json` (`{"provider": "..."}`) to skip hermit's first-run picker,
  then launches exactly one child with `env HERMIT_API_KEY=<key>` plus the
  provider-specific `HERMIT_<KEY_ENV>`, `HERMIT_PROVIDER`, `HERMIT_API_BASE`,
  `HERMIT_MODEL`. Init keeps only a `cksum` digest for P idempotence, not the
  key. `credentials` is removed if an older image left one.
- The optional "remember" cookie is AES-256-GCM ciphertext with a
  non-extractable key in IndexedDB; it is encryption at rest against the cookie
  jar, not against same-origin script (no browser-only scheme can be).
- Serial, not VGA, carries the terminal: CJK reaches xterm.js as UTF-8. ncurses'
  OSC P palette writes are rewritten to OSC 4 by the page.
- Mouse input is encoded by the page. DECSET 1000/1002 in the guest output is
  also seen by xterm.js's parser, but its `CoreMouseService` emits X10
  sequences on `onBinary`, while the serial port is wired only to `onData`.
  `translatePalette()` watches CSI `? Pm h/l`, `applyDecPrivate()` tracks
  9/1000/1002/1003 and 1006/1016, and the first serial frame force-enables
  DRAG. DOM `mousedown/mousemove/mouseup/wheel` are encoded into X10 3-byte
  `ESC [ M b x y` or SGR `ESC [ < b ; x ; y M/m` sequences and written to
  ttyS0 with 1-based coordinates (ncurses subtracts 33 from each coordinate
  byte).
- The wheel listener is capture-phase and *always* calls `preventDefault()` +
  `stopImmediatePropagation()`, including when mouse reporting is NONE.
  Otherwise xterm.js's unconditional `scrollback:0` wheel fallback emits
  `ESC[A` / `ESC[B` on `onData`; those arrow bytes get typed into hermit's
  input box and leave ncurses parsing an unfinished escape, so the next
  `ctrl+p` appears dead. Clicks are intentionally **not** stopped, so xterm's
  own focus handler keeps keyboard input working after a click. Verified
  locally after wheel/click: no `ESC[A/B` or `ESC[M` in the input, `ctrl+p`
  still opens the palette, escape closes it, and wheeling moves the picker's
  inverse-video selection.
- Shift+Tab is translated in the page. The browser emits `ESC[Z`, but the
  guest's ncurses build has enabled the kitty keyboard protocol and its TUI
  binds the key as CSI u `ESC[9;2u`. Sending `ESC[Z` leaves the approval
  label unchanged; sending `ESC[9;2u` cycles `auto -> YOLO -> ask` and prints
  `approval: ...`. `attachCustomKeyEventHandler()` therefore intercepts only
  unmodified Shift+Tab and writes the CSI u form to ttyS0.
- Desktop density is a page-level choice, not a rendering bug. `fitGrid()`
  targets a 140x38 grid and clamps the font to 11-20 px. Measured locally:
  1280x800 -> 13 px / 152x39, 1440x900 -> 15 px / 183x42, 1920x1080 ->
  18 px / 168x41, versus the old ~23 px / 120 columns on a 1920 panel. The
  remaining empty middle and right-hand side panel are drawn by `src/tui.c`'s
  `is_home()` / `layout()`: changing them requires rebuilding the 32-bit image
  and re-uploading the COS prefix, not just deploying HTML.
- tcc (i386) and musl headers/crt/lib are in the image. The pinned tcc build
  has `CONFIG_TCC_CRTPREFIX=/usr/lib/i386-linux-gnu`, so `crt1.o`, `crti.o`,
  `crtn.o` must exist at that path; `-L`/`-B` do not change it.
  `demo/boot-hermit.mjs` boots the image in v86 and asserts env injection,
  absence of `credentials`, and `tcc -o /tmp/t /tmp/t.c && /tmp/t`.

Verification: `make check` green; `BOOT OK` 15/15; local desktop visit with
real key answers `17*23 -> 391`; reload restores the encrypted cookie;
iPhone 13 viewport reaches the TUI with the soft keys; local mouse tests see
X10 bytes on serial0, a centre-cell click at 0-based (76,19) encodes as wire
bytes (109,52), the input stays clean after wheel/click, the picker selection
moves on wheel, and Shift+Tab cycles the approval label.

## Reproducing

The probes were freestanding 32-bit static binaries used as `/init` in
one-file initramfs images:

```sh
gcc -m32 -static -nostdlib -ffreestanding -fno-pic -Os -o probe probe.c
( cd ir && cp ../probe init && find . -print0 |
    cpio --null -o -H newc | gzip -9 > probe.cpio.gz )
podman run --rm --security-opt label=disable -v "$PWD":/w -w /w \
  mcr.microsoft.com/playwright:v1.49.0-noble node run.mjs
```

Two traps in writing such a probe by hand: socketcall is int 0x80/syscall 102
with `LISTEN` = **4** (not 13), and `struct ifreq` puts the address at offset
16 -- overlapping a `short flags` field there shifts it to 18 and every
`SIOCSIF*` returns `EINVAL`. Interface ioctls also fail `ENOTTY` on `/dev/null`;
do them on an `AF_INET`/`SOCK_DGRAM` socket.
