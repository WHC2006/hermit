/** `crypto.randomUUID` exists only in secure contexts. Hermit serves UI Next
 * at http://hermit.local inside the Android WebView, which is not one; the
 * OpenUI AgentInterface calls crypto.randomUUID() on send and would otherwise
 * throw "crypto.randomUUID is not a function" before the turn ever starts.
 * Define a getRandomValues-based v4 UUID before any UI module runs. */
function uuidV4(): string {
  const b = new Uint8Array(16);
  const c = globalThis.crypto;
  if (c && typeof c.getRandomValues === "function") c.getRandomValues(b);
  else for (let i = 0; i < 16; i++) b[i] = Math.floor(Math.random() * 256);
  b[6] = (b[6] & 0x0f) | 0x40;
  b[8] = (b[8] & 0x3f) | 0x80;
  let s = "";
  for (let i = 0; i < 16; i++) s += (b[i] + 256).toString(16).slice(1);
  return `${s.slice(0, 8)}-${s.slice(8, 12)}-${s.slice(12, 16)}-${s.slice(16, 20)}-${s.slice(20)}`;
}

if (
  typeof globalThis.crypto !== "undefined" &&
  typeof globalThis.crypto.randomUUID !== "function"
) {
  const define = (obj: object) => {
    try {
      Object.defineProperty(obj, "randomUUID", {
        value: uuidV4,
        configurable: true,
        writable: true,
      });
    } catch {
      /* a locked-down crypto object: the other target may still accept it */
    }
  };
  if (typeof Crypto !== "undefined") define(Crypto.prototype);
  if (typeof globalThis.crypto.randomUUID !== "function") {
    define(globalThis.crypto);
  }
}
