/* The cst-webui/1 client: state snapshot, event stream, and the few POSTs
 * the page needs. No framework, no build step — a module the server ships
 * as-is.
 *
 * Token handling follows docs/webui.md: it arrives in the URL fragment
 * (#token=…) or the query string, and is sent as Authorization: Bearer.
 * The fragment never reaches the server that way, so the token does not end
 * up in an access log. */

const base = "";

/** Read ?token= or #token=, then drop it from the address bar. */
export function readToken() {
  const q = new URLSearchParams(location.search);
  let t = q.get("token");
  if (!t && location.hash.startsWith("#")) {
    t = new URLSearchParams(location.hash.slice(1)).get("token");
  }
  if (t) {
    try {
      localStorage.setItem("hermit-token", t);
    } catch {
      /* private mode: keep it in memory only */
    }
    q.delete("token");
    const qs = q.toString();
    history.replaceState(
      null,
      "",
      location.pathname + (qs ? "?" + qs : "") + location.hash.replace(/^#token=[^&]*/, ""),
    );
  }
  if (!t) {
    try {
      t = localStorage.getItem("hermit-token");
    } catch {
      t = null;
    }
  }
  return t || "";
}

let token = readToken();

export function setToken(t) {
  token = t || "";
  try {
    localStorage.setItem("hermit-token", token);
  } catch {
    /* ignore */
  }
}

function headers(extra) {
  const h = Object.assign({ Accept: "application/json" }, extra || {});
  if (token) h.Authorization = "Bearer " + token;
  return h;
}

/* ── transport ────────────────────────────────────────────────────────
 *
 * Two hosts serve this page and they must not diverge:
 *
 *   browser  — hermit --web: fetch() + an SSE stream over loopback
 *   native   — the Android shell: Engine.request()/Engine.poll(), the same
 *              cst-webui/1 handlers called in-process through JNI
 *
 * Everything above this layer (app.js, model.js, render.js) only sees JSON,
 * so the native path needs no second implementation of the UI. */
const native = typeof window !== "undefined" ? window.Engine : null;
export const isNative = !!(native && typeof native.request === "function");

/* NativeEventStream: Window.Engine.poll() returns whatever SSE frames the
 * engine emitted since the last call, so the same parser reads them. */
class NativeEventStream {
  constructor({ onEvent, onOpen, onClose }) {
    this.onEvent = onEvent;
    this.onOpen = onOpen;
    this.onClose = onClose;
    this.stopped = false;
    this.live = false;
    this.lastSeq = 0;
    this.tail = ""; /* a frame split across two polls */
  }
  start() {
    this.stopped = false;
    const tick = () => {
      if (this.stopped) return;
      let frames = "";
      try {
        frames = native.poll() || "";
      } catch (e) {
        /* Report the drop once per outage, then keep polling: the bridge is
         * in-process, so the next tick is the recovery attempt. */
        if (this.live) {
          this.live = false;
          if (this.onClose) this.onClose(e);
        }
        this.timer = setTimeout(tick, 600);
        return;
      }
      if (!this.live) {
        this.live = true;
        if (this.onOpen) this.onOpen();
      }
      if (frames) this.feed(frames);
      this.timer = setTimeout(tick, frames ? 0 : 60);
    };
    tick();
  }
  stop() {
    this.stopped = true;
    if (this.timer) clearTimeout(this.timer);
  }
  feed(text) {
    const parts = (this.tail + text).split("\n\n");
    /* poll() hands over whole frames, but a bridge that truncates at its own
     * buffer boundary would leave a half frame: keep it for the next call
     * instead of parsing (and dropping) it now. */
    this.tail = parts.pop() || "";
    for (const chunk of parts) {
      if (!chunk.trim()) continue;
      let data = [];
      for (const line of chunk.split("\n")) {
        if (line.startsWith("data:")) data.push(line.slice(5).replace(/^ /, ""));
        else if (line.startsWith("id:")) {
          const n = Number(line.slice(3).trim());
          if (Number.isFinite(n) && n > this.lastSeq) this.lastSeq = n;
        }
      }
      if (!data.length) continue;
      let ev;
      try {
        ev = JSON.parse(data.join("\n"));
      } catch {
        continue;
      }
      /* The cursor lives in the engine (JNI), so a poll never replays a frame
       * and there is nothing to dedupe here; lastSeq is kept only to know
       * where the stream is. */
      if (typeof ev.seq === "number" && ev.seq > this.lastSeq) this.lastSeq = ev.seq;
      if (this.onEvent) this.onEvent(ev);
    }
  }
}

export class ApiError extends Error {
  constructor(status, body) {
    super((body && (body.error || body.message)) || "HTTP " + status);
    this.status = status;
    this.body = body;
  }
  get needKey() {
    return !!(this.body && this.body.need_key);
  }
}

function parseBody(text) {
  if (!text) return null;
  try {
    return JSON.parse(text);
  } catch {
    return { raw: text };
  }
}

async function req(method, path, body) {
  if (isNative) {
    /* The bridge hands back {status, ctype, body} — the HTTP response it
     * would have sent, minus the socket. */
    const raw = native.request(
      method,
      path,
      body === undefined ? "" : JSON.stringify(body),
    );
    const r = JSON.parse(raw);
    const data = parseBody(r.body);
    if (r.status < 200 || r.status >= 300) throw new ApiError(r.status, data);
    return data;
  }
  const opt = { method, headers: headers(), credentials: "same-origin" };
  if (body !== undefined) {
    opt.headers["Content-Type"] = "application/json";
    opt.body = JSON.stringify(body);
  }
  const r = await fetch(base + path, opt);
  const text = await r.text();
  const data = parseBody(text);
  if (!r.ok) throw new ApiError(r.status, data);
  return data;
}

export const api = {
  state: () => req("GET", "/api/state"),
  sessions: () => req("GET", "/api/sessions"),
  session: (from = 0) => req("GET", "/api/session?from=" + from),
  newSession: () => req("POST", "/api/sessions/new", {}),
  switchSession: (id) => req("POST", "/api/sessions/switch", { id }),
  renameSession: (id, title) => req("POST", "/api/sessions/rename", { id, title }),
  deleteSession: (id) => req("POST", "/api/sessions/delete", { id }),
  turn: (text) => req("POST", "/api/turn", { text }),
  /* While a turn runs, a new message is a steering instruction, not a new
   * turn: the engine stops the conflicting queued actions and applies it. */
  steer: (message) => req("POST", "/api/task", { message }),
  /* The task controls behind TUI /task: the runtime snapshot (jobs, goal,
   * read-only/paused/delegation) and the switches themselves. */
  task: () => req("GET", "/api/task"),
  taskControl: (patch) => req("POST", "/api/task", patch),
  cancelJob: (id, force) =>
    req("POST", "/api/jobs/cancel", force ? { job_id: id, force: true } : { job_id: id }),
  pty: () => req("GET", "/api/pty"),
  ptyOpen: (cols, rows, cwd) =>
    req("POST", "/api/pty/open", cwd ? { cols, rows, cwd } : { cols, rows }),
  ptyInput: (id, data) => req("POST", "/api/pty/input", { id, data }),
  ptyInputB64: (id, b64) => req("POST", "/api/pty/input", { id, b64 }),
  ptyResize: (id, cols, rows) => req("POST", "/api/pty/resize", { id, cols, rows }),
  ptyClose: (id) => req("POST", "/api/pty/close", { id }),
  cancel: () => req("POST", "/api/cancel", {}),
  retry: (text) => req("POST", "/api/retry", text === undefined ? {} : { text }),
  permission: (id, answer) => req("POST", "/api/permission", { id, answer }),
  askUser: (id, text, dismiss) =>
    req("POST", "/api/ask_user", dismiss ? { id, dismiss: true } : { id, text }),
  config: (patch) => req("POST", "/api/config", patch),
  settings: () => req("GET", "/api/settings"),
  setSettings: (patch) => req("POST", "/api/settings", patch),
  permissions: () => req("GET", "/api/permissions"),
  resetPermissions: () => req("DELETE", "/api/permissions"),
  workspace: (path) => req("POST", "/api/workspace", { path }),
  providers: () => req("GET", "/api/providers"),
  setProvider: (name, key) => req("POST", "/api/provider", key ? { name, key } : { name }),
  setKey: (key) => req("POST", "/api/key", { key }),
  models: (refresh) => req("GET", "/api/models" + (refresh ? "?refresh=1" : "")),
  extensions: () => req("GET", "/api/extensions"),
  reloadExtensions: () => req("POST", "/api/extensions/reload", {}),
  /* The route reads "on" (see h_ext_trust_x): sending "trusted" would be
   * a 400, which is what the panel's button silently did before. */
  trustExtensions: (on) => req("POST", "/api/extensions/trust", { on: !!on }),
  /* .agent/workers.json: the model routing and budgets of sub-agents. */
  workers: () => req("GET", "/api/workers/config"),
  setWorkers: (config) => req("POST", "/api/workers/config", config),
  cancelWorker: (id) => req("POST", "/api/workers/cancel", { worker_id: id }),
  /* An isolated worker's delta: preview, or three-way merge into the
   * workspace (the user's index is never touched by the engine). */
  worktree: (path, integrate) =>
    req("POST", "/api/worktree", integrate ? { worktree: path, integrate: true } : { worktree: path }),
  runSkill: (name, task) => req("POST", "/api/skill", task ? { name, task } : { name }),
  init: () => req("POST", "/api/init", {}),
  diff: (path) => req("GET", "/api/diff" + (path ? "?path=" + encodeURIComponent(path) : "")),
  /* /api/export answers text/markdown, not JSON: req() hands back {raw} for
   * a body it cannot parse, which is exactly the document. Going through
   * req() also means the native host works — a plain fetch() would reach
   * the WebView's asset interceptor, which has no /api routes. */
  exportMd: () => req("GET", "/api/export").then((d) => (d && typeof d === "object" ? d.raw || "" : String(d || ""))),
  undo: () => req("POST", "/api/undo", {}),
  compact: () => req("POST", "/api/compact", {}),
  attach: (blob, name) => {
    const url = "/api/attach?name=" + encodeURIComponent(name || "image.png");
    if (isNative) {
      /* The bridge carries text, so the bytes go as base64 and the C side
       * decodes them into the same POST body the browser would send. */
      return blobToBase64(blob)
        .then((b64) => native.request("POST", url, JSON.stringify({ b64: b64 })))
        .then((raw) => {
          const r = JSON.parse(raw);
          const data = parseBody(r.body);
          if (r.status < 200 || r.status >= 300) throw new ApiError(r.status, data);
          return data;
        });
    }
    return fetch(url, {
      method: "POST",
      headers: headers({ "Content-Type": blob.type || "application/octet-stream" }),
      credentials: "same-origin",
      body: blob,
    }).then((r) => (r.ok ? r.json() : r.json().then((b) => Promise.reject(new ApiError(r.status, b)))));
  },
  attachClear: () => req("DELETE", "/api/attach"),
  /* The forge: GET lists the apps the store holds and where it looks for the
   * shell template; POST takes the spec itself as the body (not a wrapper —
   * the same JSON `hermit --forge --spec` reads), so it cannot drift from
   * the command line's format. */
  forge: () => req("GET", "/api/forge"),
  forgeBuild: (spec) => req("POST", "/api/forge", spec),
  forgeDelete: (sha256) =>
    req("DELETE", "/api/forge?sha256=" + encodeURIComponent(sha256)),
  forgeInstall: (sha256) =>
    req("GET", "/api/forge/apk?sha256=" + encodeURIComponent(sha256) + "&install=1"),
  /* The release check: says whether a newer tag is published. It never
   * downloads anything — the platform's own installer does the swap, which
   * is why the reply carries a page URL instead of a file. */
  update: (refresh) => req("GET", "/api/update" + (refresh ? "?refresh=1" : "")),
  quit: () => req("POST", "/api/quit", undefined),
};

function blobToBase64(blob) {
  return new Promise((resolve, reject) => {
    const fr = new FileReader();
    fr.onerror = () => reject(fr.error || new Error("cannot read the image"));
    fr.onload = () => {
      const s = String(fr.result || "");
      resolve(s.slice(s.indexOf(",") + 1));
    };
    fr.readAsDataURL(blob);
  });
}

/** EventSource cannot set an Authorization header, so the token rides in the
 * query string — the one path docs/webui.md documents for it. */
export function eventUrl(since) {
  const q = new URLSearchParams();
  if (since) q.set("since", String(since));
  if (token) q.set("token", token);
  const qs = q.toString();
  return "/api/events" + (qs ? "?" + qs : "");
}

/* The host's event stream: an SSE loop in a browser, a poller in the native
 * shell. Both call onEvent with the same decoded objects, so app.js does not
 * branch on the host. */
export function openEventStream(opts) {
  const s = isNative ? new NativeEventStream(opts) : new EventStream(opts);
  s.start();
  return s;
}

/**
 * The browser host's reconnecting SSE reader, built on fetch(ReadableStream)
 * rather than EventSource: EventSource hides the HTTP status (a 401 would
 * just retry forever with no explanation) and cannot send an Authorization
 * header.
 */
class EventStream {
  constructor({ onEvent, onOpen, onClose, onRetry }) {
    this.onEvent = onEvent;
    this.onOpen = onOpen;
    this.onClose = onClose;
    this.onRetry = onRetry;
    this.lastSeq = 0;
    this.ctrl = null;
    this.stopped = false;
    this.attempt = 0;
  }

  start() {
    this.stopped = false;
    this._loop();
  }

  stop() {
    this.stopped = true;
    if (this.ctrl) this.ctrl.abort();
  }

  async _loop() {
    while (!this.stopped) {
      this.ctrl = new AbortController();
      try {
        const r = await fetch(eventUrl(this.lastSeq), {
          headers: headers({ Accept: "text/event-stream" }),
          credentials: "same-origin",
          signal: this.ctrl.signal,
          cache: "no-store",
        });
        if (!r.ok) {
          const body = await r.text().catch(() => "");
          throw new ApiError(r.status, { error: body || "events " + r.status });
        }
        this.attempt = 0;
        if (this.onOpen) this.onOpen();
        await this._pump(r.body);
      } catch (e) {
        if (this.stopped) return;
        if (this.onClose) this.onClose(e);
      }
      if (this.stopped) return;
      this.attempt = Math.min(this.attempt + 1, 6);
      const delay = Math.min(400 * 2 ** (this.attempt - 1), 8000);
      if (this.onRetry) this.onRetry(delay, this.attempt);
      await new Promise((res) => setTimeout(res, delay));
    }
  }

  async _pump(stream) {
    const reader = stream.getReader();
    const dec = new TextDecoder();
    let buf = "";
    let data = [];
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      buf += dec.decode(value, { stream: true });
      let nl;
      while ((nl = buf.indexOf("\n")) >= 0) {
        let line = buf.slice(0, nl);
        buf = buf.slice(nl + 1);
        if (line.endsWith("\r")) line = line.slice(0, -1);
        if (line === "") {
          if (data.length) {
            const payload = data.join("\n");
            data = [];
            this._dispatch(payload);
          }
          continue;
        }
        if (line.startsWith(":")) continue; // heartbeat
        if (line.startsWith("data:")) data.push(line.slice(5).replace(/^ /, ""));
        else if (line.startsWith("id:")) {
          const n = Number(line.slice(3).trim());
          if (Number.isFinite(n) && n > this.lastSeq) this.lastSeq = n;
        }
      }
    }
  }

  _dispatch(payload) {
    let ev;
    try {
      ev = JSON.parse(payload);
    } catch {
      return;
    }
    if (typeof ev.seq === "number" && ev.seq > this.lastSeq) this.lastSeq = ev.seq;
    if (this.onEvent) this.onEvent(ev);
  }
}
