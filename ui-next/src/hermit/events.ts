/** Single fan-out event bus for cst-webui/1 SSE.
 *
 * Android JNI has one process-wide poll cursor; only one consumer may call
 * Engine.poll(). Desktop --web uses one reconnecting fetch SSE. Both paths
 * decode frames once and broadcast to subscribers (main turn, side-ask, PTY).
 */

export type HermitEvent = Record<string, unknown> & {
  type?: string;
  seq?: number;
};

type Listener = (ev: HermitEvent) => void;

type NativeEngine = {
  request: (method: string, path: string, body: string) => string;
  poll: () => string;
};

function nativeEngine(): NativeEngine | null {
  const w = window as unknown as { Engine?: NativeEngine };
  const e = w.Engine;
  return e && typeof e.request === "function" && typeof e.poll === "function"
    ? e
    : null;
}

function token(): string {
  try {
    const q = new URLSearchParams(location.search);
    let t = q.get("token");
    if (!t && location.hash.startsWith("#")) {
      t = new URLSearchParams(location.hash.slice(1)).get("token");
    }
    if (t) localStorage.setItem("hermit-token", t);
    if (!t) t = localStorage.getItem("hermit-token");
    return t || "";
  } catch {
    return "";
  }
}

function eventsUrl(since?: number): string {
  const q = new URLSearchParams();
  if (since != null && since > 0) q.set("since", String(since));
  const t = token();
  if (t) q.set("token", t);
  const qs = q.toString();
  return `/api/events${qs ? `?${qs}` : ""}`;
}

function parseFrames(
  text: string,
  tail: { v: string },
  onFrame: (payload: string, eventName: string) => void,
): void {
  const parts = (tail.v + text).split("\n\n");
  tail.v = parts.pop() || "";
  for (const chunk of parts) {
    if (!chunk.trim() || chunk.startsWith(":")) continue;
    let data: string[] = [];
    let eventName = "message";
    for (const line of chunk.split("\n")) {
      if (line.startsWith("data:")) data.push(line.slice(5).replace(/^ /, ""));
      else if (line.startsWith("event:"))
        eventName = line.slice(6).trim() || "message";
    }
    if (!data.length) continue;
    onFrame(data.join("\n"), eventName);
  }
}

class HermitEventBus {
  private listeners = new Set<Listener>();
  private started = false;
  private stopped = false;
  private seenSeq = 0;
  private timer: ReturnType<typeof setTimeout> | null = null;
  private ctrl: AbortController | null = null;
  private nativeTail = { v: "" };
  private attempt = 0;

  subscribe(fn: Listener): () => void {
    this.listeners.add(fn);
    this.ensureStarted();
    return () => {
      this.listeners.delete(fn);
    };
  }

  /** Highest SSE seq seen so far; used to bound replay windows. */
  currentSeq(): number {
    return this.seenSeq;
  }

  /** Wait until predicate matches or signal aborts / timeout. */
  waitFor(
    pred: (ev: HermitEvent) => boolean,
    opts?: { signal?: AbortSignal; timeoutMs?: number },
  ): Promise<HermitEvent> {
    return new Promise((resolve, reject) => {
      let done = false;
      const finish = (fn: () => void) => {
        if (done) return;
        done = true;
        unsub();
        opts?.signal?.removeEventListener("abort", onAbort);
        if (tid != null) clearTimeout(tid);
        fn();
      };
      const onAbort = () =>
        finish(() => reject(new DOMException("Aborted", "AbortError")));
      const unsub = this.subscribe((ev) => {
        if (pred(ev)) finish(() => resolve(ev));
      });
      opts?.signal?.addEventListener("abort", onAbort);
      const tid =
        opts?.timeoutMs != null
          ? setTimeout(
              () => finish(() => reject(new Error("event wait timeout"))),
              opts.timeoutMs,
            )
          : null;
      if (opts?.signal?.aborted) onAbort();
    });
  }

  private emit(ev: HermitEvent) {
    if (typeof ev.seq === "number" && ev.seq > this.seenSeq) this.seenSeq = ev.seq;
    for (const fn of [...this.listeners]) {
      try {
        fn(ev);
      } catch {
        /* isolate subscribers */
      }
    }
  }

  private ensureStarted() {
    if (this.started) return;
    this.started = true;
    this.stopped = false;
    if (nativeEngine()) this.nativeLoop();
    else void this.httpLoop();
  }

  private nativeLoop() {
    const tick = () => {
      if (this.stopped) return;
      const eng = nativeEngine();
      if (!eng) {
        this.timer = setTimeout(tick, 200);
        return;
      }
      let frames = "";
      try {
        frames = eng.poll() || "";
      } catch {
        this.timer = setTimeout(tick, 600);
        return;
      }
      if (frames) {
        parseFrames(frames, this.nativeTail, (payload, eventName) => {
          try {
            const ev = JSON.parse(payload) as HermitEvent;
            if (!ev.type && eventName && eventName !== "message")
              ev.type = eventName;
            this.emit(ev);
          } catch {
            /* ignore */
          }
        });
      }
      this.timer = setTimeout(tick, frames ? 0 : 60);
    };
    tick();
  }

  private async httpLoop() {
    while (!this.stopped) {
      this.ctrl = new AbortController();
      try {
        const r = await fetch(eventsUrl(this.seenSeq), {
          headers: {
            Accept: "text/event-stream",
            ...(token() ? { Authorization: `Bearer ${token()}` } : {}),
          },
          credentials: "same-origin",
          signal: this.ctrl.signal,
          cache: "no-store",
        });
        if (!r.ok || !r.body) throw new Error(`events HTTP ${r.status}`);
        this.attempt = 0;
        const reader = r.body.getReader();
        const dec = new TextDecoder();
        const tail = { v: "" };
        for (;;) {
          const { done, value } = await reader.read();
          if (done) break;
          const chunk = dec.decode(value, { stream: true });
          parseFrames(chunk, tail, (payload, eventName) => {
            try {
              const ev = JSON.parse(payload) as HermitEvent;
              if (!ev.type && eventName && eventName !== "message")
                ev.type = eventName;
              this.emit(ev);
            } catch {
              /* ignore */
            }
          });
        }
      } catch (e) {
        if (this.stopped) return;
        if ((e as Error)?.name === "AbortError") return;
      }
      if (this.stopped) return;
      this.attempt = Math.min(this.attempt + 1, 6);
      const delay = Math.min(400 * 2 ** (this.attempt - 1), 8000);
      await new Promise((res) => setTimeout(res, delay));
    }
  }

  stop() {
    this.stopped = true;
    this.started = false;
    if (this.timer) clearTimeout(this.timer);
    this.timer = null;
    this.ctrl?.abort();
    this.ctrl = null;
  }
}

let bus: HermitEventBus | null = null;

export function hermitEvents(): HermitEventBus {
  if (!bus) bus = new HermitEventBus();
  return bus;
}

export function isNativeEngine(): boolean {
  return !!nativeEngine();
}
