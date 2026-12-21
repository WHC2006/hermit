import { useCallback, useEffect, useRef, useState } from "react";
import { ApiError, hermitApi, type HermitPtyAttach, type HermitPtyInfo } from "./api";
import { hermitEvents, type HermitEvent } from "./events";
import {
  createTerm,
  decodeB64,
  encodeB64Utf8,
  type TermHandle,
} from "./term";

type Props = { onClose: () => void };

const STORE_KEY = "hermit-pty-session";
const INPUT_FLUSH_MS = 4;
const INPUT_BATCH_MAX = 4096;

function storedId(): string {
  try {
    return localStorage.getItem(STORE_KEY) || "";
  } catch {
    return "";
  }
}

function storeId(id: string) {
  try {
    if (id) localStorage.setItem(STORE_KEY, id);
    else localStorage.removeItem(STORE_KEY);
  } catch {
    /* ignore */
  }
}

function b64ByteLength(b64: string): number {
  if (!b64) return 0;
  const pad = b64.endsWith("==") ? 2 : b64.endsWith("=") ? 1 : 0;
  return Math.max(0, Math.floor((b64.length * 3) / 4) - pad);
}

function keySequence(e: KeyboardEvent, appCursor: boolean, appKeypad: boolean): string | null {
  const k = e.key;
  const ctrl = e.ctrlKey && !e.metaKey;
  const alt = e.altKey;
  const shift = e.shiftKey;
  let data = "";
  const arrows: Record<string, string> = {
    ArrowUp: "A",
    ArrowDown: "B",
    ArrowRight: "C",
    ArrowLeft: "D",
  };
  const tilde: Record<string, string> = {
    Insert: "2",
    Delete: "3",
    PageUp: "5",
    PageDown: "6",
    F5: "15",
    F6: "17",
    F7: "18",
    F8: "19",
    F9: "20",
    F10: "21",
    F11: "23",
    F12: "24",
  };
  if (k in arrows) {
    const suffix = arrows[k];
    data = appCursor ? `\x1bO${suffix}` : `\x1b[${suffix}`;
  } else if (k === "Enter") {
    data = "\r";
  } else if (k === "Backspace") {
    data = "\x7f";
  } else if (k === "Tab") {
    data = shift ? "\x1b[Z" : "\t";
  } else if (k === "Escape") {
    data = "\x1b";
  } else if (k === "Home") {
    data = appCursor ? "\x1bOH" : "\x1b[H";
  } else if (k === "End") {
    data = appCursor ? "\x1bOF" : "\x1b[F";
  } else if (k in tilde) {
    data = `\x1b[${tilde[k]}~`;
  } else if (k === "F1") data = appKeypad ? "\x1bOP" : "\x1b[11~";
  else if (k === "F2") data = appKeypad ? "\x1bOQ" : "\x1b[12~";
  else if (k === "F3") data = appKeypad ? "\x1bOR" : "\x1b[13~";
  else if (k === "F4") data = appKeypad ? "\x1bOS" : "\x1b[14~";
  else if (ctrl && k.length === 1) {
    const upper = k.toUpperCase();
    if (upper >= "A" && upper <= "Z") {
      data = String.fromCharCode(upper.charCodeAt(0) - 64);
    } else if (k === " ") data = "\x00";
    else if (k === "[") data = "\x1b";
    else if (k === "\\") data = "\x1c";
    else if (k === "]") data = "\x1d";
    else if (k === "^") data = "\x1e";
    else if (k === "_") data = "\x1f";
    else if (k === "@") data = "\x00";
  } else if (k.length === 1 && !e.metaKey) {
    data = k;
  }
  if (!data) return null;
  if (alt && !ctrl && k !== "Escape") data = "\x1b" + data;
  return data;
}

export function TermPanel({ onClose }: Props) {
  const hostRef = useRef<HTMLDivElement | null>(null);
  const inputRef = useRef<HTMLTextAreaElement | null>(null);
  const termRef = useRef<TermHandle | null>(null);
  const idRef = useRef<string | null>(null);
  const aliveRef = useRef(false);
  const readyRef = useRef(false);
  const expectedRef = useRef<number | null>(null);
  const pendingRef = useRef<HermitEvent[]>([]);
  const resyncRef = useRef(false);
  const composingRef = useRef(false);
  const inputQueueRef = useRef<string[]>([]);
  const sendingRef = useRef(false);
  const flushTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);
  const resizeTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);
  const attachGenRef = useRef(0);
  const aliveStateRef = useRef(false);
  const actionRef = useRef<{
    reconnect: () => Promise<void>;
    end: () => Promise<void>;
  } | null>(null);

  const [meta, setMeta] = useState<HermitPtyInfo | null>(null);
  const [alive, setAliveState] = useState(false);
  const [closed, setClosed] = useState(false);
  const [exited, setExited] = useState<{ code: number | null } | null>(null);
  const [err, setErr] = useState("");
  const [busy, setBusy] = useState(false);

  const setAlive = useCallback((v: boolean) => {
    aliveRef.current = v;
    aliveStateRef.current = v;
    setAliveState(v);
  }, []);

  const focusInput = useCallback(() => {
    const el = inputRef.current;
    if (el) {
      try {
        el.focus({ preventScroll: true });
      } catch {
        el.focus();
      }
    }
  }, []);

  const queueInput = useCallback((text: string) => {
    if (!text || !idRef.current || !aliveRef.current) return;
    inputQueueRef.current.push(text);
    if (flushTimerRef.current == null) {
      flushTimerRef.current = setTimeout(() => {
        flushTimerRef.current = null;
        void (async () => {
          if (sendingRef.current) return;
          sendingRef.current = true;
          while (inputQueueRef.current.length) {
            const id = idRef.current;
            if (!id || !aliveRef.current) {
              inputQueueRef.current = [];
              break;
            }
            let batch = "";
            while (
              inputQueueRef.current.length &&
              batch.length < INPUT_BATCH_MAX
            ) {
              batch += inputQueueRef.current.shift();
            }
            if (!batch) continue;
            try {
              await hermitApi.ptyInputB64(id, encodeB64Utf8(batch));
            } catch (e) {
              if (e instanceof ApiError && e.status === 404) {
                setAlive(false);
                setExited({ code: null });
                setErr("终端会话已不存在");
              }
              break;
            }
          }
          sendingRef.current = false;
        })();
      }, INPUT_FLUSH_MS);
    }
  }, [setAlive]);

  useEffect(() => {
    const host = hostRef.current;
    if (!host) return;
    const term = createTerm(host);
    termRef.current = term;
    let disposed = false;

    const resizeToFit = () => {
      if (disposed || !termRef.current) return;
      const m = term.measure();
      if (m.cols === term.cols && m.rows === term.rows) return;
      term.resize(m.cols, m.rows);
      const id = idRef.current;
      if (id && aliveRef.current) {
        void hermitApi.ptyResize(id, term.cols, term.rows).catch(() => {});
      }
    };
    resizeToFit();

    const applyMeta = (a: HermitPtyInfo) => {
      if (!a) return;
      setMeta({
        id: a.id || "",
        shell: a.shell,
        interpreter: a.interpreter,
        embedded: a.embedded,
        cwd: a.cwd,
        cols: a.cols,
        rows: a.rows,
        alive: a.alive,
        exited: a.exited,
        exit_code: a.exit_code,
        total_bytes: a.total_bytes,
      });
    };

    const feedAttachReplay = (a: HermitPtyAttach, forceReset: boolean) => {
      if (forceReset || a.reset) term.reset();
      const replay = decodeB64(a.replay || "");
      if (replay) term.feed(replay);
      if (typeof a.offset === "number") expectedRef.current = a.offset;
      else if (typeof a.total_bytes === "number")
        expectedRef.current = a.total_bytes;
      else expectedRef.current = null;
      applyMeta(a);
      const isAlive = a.alive !== false && !a.exited;
      setAlive(isAlive);
      if (a.exited) {
        setExited({ code: typeof a.exit_code === "number" ? a.exit_code : null });
        if (!a.alive) {
          /* replay ring may not contain the exit notice; keep it visible. */
        }
      } else {
        setExited(null);
      }
    };

    const processPtyOut = (ev: HermitEvent) => {
      if (disposed) return;
      const b64 =
        typeof ev.data === "string"
          ? ev.data
          : typeof ev.b64 === "string"
            ? ev.b64
            : "";
      if (!b64) return;
      const bytes =
        typeof ev.bytes === "number" && Number.isFinite(ev.bytes)
          ? ev.bytes
          : b64ByteLength(b64);
      const off =
        typeof ev.offset === "number" && Number.isFinite(ev.offset)
          ? ev.offset
          : null;
      const exp = expectedRef.current;
      if (off != null) {
        if (exp != null && off < exp) return;
        if (exp != null && off > exp) {
          void resync(exp);
          return;
        }
      }
      term.feed(decodeB64(b64));
      if (off != null) expectedRef.current = off + bytes;
      else if (exp != null) expectedRef.current = exp + bytes;
    };

    const drainPending = () => {
      const list = pendingRef.current;
      pendingRef.current = [];
      for (const ev of list) {
        if (String(ev.type || "") === "pty_out" && String(ev.id || "") === idRef.current)
          processPtyOut(ev);
        else if (String(ev.type || "") === "pty_exit" && String(ev.id || "") === idRef.current)
          handleExit(ev);
      }
    };

    const handleExit = (ev: HermitEvent) => {
      const code =
        typeof ev.exit_code === "number"
          ? ev.exit_code
          : typeof ev.code === "number"
            ? ev.code
            : null;
      setAlive(false);
      setExited({ code });
      term.feed(`\r\n[process exited ${code != null ? code : "?"}]\r\n`);
    };

    const doAttach = async (
      id: string,
      offset: number | null,
      initial: boolean,
    ): Promise<boolean> => {
      const gen = ++attachGenRef.current;
      readyRef.current = false;
      if (initial) pendingRef.current = [];
      const a = await hermitApi.ptyAttach(id, offset ?? undefined);
      if (disposed || gen !== attachGenRef.current || idRef.current !== id)
        return false;
      feedAttachReplay(a, initial);
      readyRef.current = true;
      drainPending();
      resizeToFit();
      focusInput();
      return true;
    };

    const resync = async (expected: number) => {
      const id = idRef.current;
      if (!id || resyncRef.current || disposed) return;
      resyncRef.current = true;
      readyRef.current = false;
      try {
        await doAttach(id, expected, false);
      } catch (e) {
        if (disposed) return;
        readyRef.current = true;
        setErr(e instanceof Error ? e.message : String(e));
        drainPending();
      } finally {
        resyncRef.current = false;
      }
    };

    const openNew = async () => {
      setBusy(true);
      setErr("");
      try {
        resizeToFit();
        const o = await hermitApi.ptyOpen(term.cols, term.rows);
        if (disposed) {
          if (o.id) void hermitApi.ptyClose(o.id).catch(() => {});
          return;
        }
        if (!o.id) throw new Error("服务端未返回会话 ID");
        idRef.current = o.id;
        storeId(o.id);
        setClosed(false);
        applyMeta(o);
        readyRef.current = false;
        pendingRef.current = [];
        try {
          await doAttach(o.id, null, true);
        } catch (e) {
          if (disposed) return;
          /* Open succeeded but replay failed: still follow live events. */
          expectedRef.current = typeof o.total_bytes === "number" ? o.total_bytes : null;
          readyRef.current = true;
          setAlive(!!o.alive);
          drainPending();
          setErr(e instanceof Error ? e.message : String(e));
        }
      } catch (e) {
        if (disposed) return;
        setErr(e instanceof Error ? e.message : String(e));
      } finally {
        if (!disposed) setBusy(false);
      }
    };

    const start = async () => {
      setBusy(true);
      const saved = storedId();
      if (saved) {
        idRef.current = saved;
        try {
          const ok = await doAttach(saved, null, true);
          if (ok) {
            setErr("");
            setBusy(false);
            return;
          }
        } catch (e) {
          if (disposed) return;
          if (!(e instanceof ApiError && e.status === 404)) {
            /* transient attach failure: fall back to a fresh session */
            setErr(e instanceof Error ? e.message : String(e));
          }
          idRef.current = null;
          storeId("");
        }
      }
      if (!disposed) await openNew();
    };
    void start();

    const unsub = hermitEvents().subscribe((ev) => {
      const t = String(ev.type || "");
      if (t !== "pty_out" && t !== "pty_exit") return;
      const id = idRef.current;
      if (!id || String(ev.id || "") !== id) return;
      if (!readyRef.current) {
        pendingRef.current.push(ev);
        return;
      }
      if (t === "pty_out") processPtyOut(ev);
      else handleExit(ev);
    });

    const attachKeyHandlers = () => {
      const el = inputRef.current;
      if (!el) return;
      const onKeyDown = (e: KeyboardEvent) => {
        if (e.isComposing || composingRef.current) return;
        if (e.key === "Process" || e.keyCode === 229) return;
        const ctrl = e.ctrlKey || e.metaKey;
        const copyCombo =
          e.key.toLowerCase() === "c" &&
          ((e.ctrlKey && e.shiftKey) || (e.metaKey && !e.shiftKey));
        const pasteCombo =
          e.key.toLowerCase() === "v" &&
          ((e.ctrlKey && e.shiftKey) || (e.metaKey && !e.shiftKey));
        if (ctrl && copyCombo) {
          const sel = window.getSelection()?.toString() || "";
          if (sel) {
            e.preventDefault();
            void navigator.clipboard?.writeText(sel).catch(() => {});
            return;
          }
          if (e.metaKey) return;
        }
        if (ctrl && pasteCombo) {
          e.preventDefault();
          void navigator.clipboard
            ?.readText()
            .then((text) => {
              if (text) queueInput(text.replace(/\r?\n/g, "\r"));
            })
            .catch(() => {});
          return;
        }
        const t = termRef.current;
        if (!t) return;
        const data = keySequence(e, t.appCursor, false);
        if (data == null) return;
        e.preventDefault();
        queueInput(data);
      };
      el.addEventListener("keydown", onKeyDown);
      return () => el.removeEventListener("keydown", onKeyDown);
    };
    const detachKeys = attachKeyHandlers();

    const onResize = () => {
      if (resizeTimerRef.current) clearTimeout(resizeTimerRef.current);
      resizeTimerRef.current = setTimeout(() => {
        resizeTimerRef.current = null;
        resizeToFit();
      }, 80);
    };
    window.addEventListener("resize", onResize);
    window.visualViewport?.addEventListener("resize", onResize);

    const actions = {
      reconnect: async () => {
        if (disposed || busy) return;
        const id = idRef.current;
        if (!id) {
          await openNew();
          return;
        }
        setBusy(true);
        setErr("");
        try {
          await doAttach(id, null, true);
          setClosed(false);
        } catch (e) {
          if (disposed) return;
          if (e instanceof ApiError && e.status === 404) {
            idRef.current = null;
            storeId("");
            await openNew();
          } else {
            setErr(e instanceof Error ? e.message : String(e));
          }
        } finally {
          if (!disposed) setBusy(false);
        }
      },
      end: async () => {
        const id = idRef.current;
        if (id) {
          try {
            await hermitApi.ptyClose(id);
          } catch {
            /* already gone */
          }
        }
        if (idRef.current === id) idRef.current = null;
        storeId("");
        setAlive(false);
        setClosed(true);
        setExited(null);
        inputQueueRef.current = [];
        void termRef.current?.feed("\r\n[session closed]\r\n");
      },
    };
    actionRef.current = actions;

    return () => {
      disposed = true;
      attachGenRef.current++;
      unsub();
      detachKeys?.();
      window.removeEventListener("resize", onResize);
      window.visualViewport?.removeEventListener?.("resize", onResize);
      if (resizeTimerRef.current) clearTimeout(resizeTimerRef.current);
      if (flushTimerRef.current) clearTimeout(flushTimerRef.current);
      flushTimerRef.current = null;
      /* Closing the panel only detaches; the PTY survives for reattach. */
      readyRef.current = false;
      idRef.current = null;
      aliveRef.current = false;
      actionRef.current = null;
      term.destroy();
      termRef.current = null;
    };
  }, [focusInput, queueInput, setAlive]);

  const interpreter = meta?.interpreter || "";
  const isLazybox = interpreter === "lazybox";
  const engineLabel = isLazybox
    ? "lazybox sh · embedded"
    : interpreter || meta?.shell || "";

  const onInput = (el: HTMLTextAreaElement) => {
    if (composingRef.current) return;
    const value = el.value;
    if (!value) return;
    el.value = "";
    queueInput(value);
  };

  return (
    <div className="pty-layer" role="dialog" aria-label="终端">
      <div className="pty-chrome">
        <span className="pty-title">
          终端{engineLabel ? ` · ${engineLabel}` : ""}
          {busy ? " · 连接中…" : ""}
          {exited
            ? ` · 已结束（${exited.code != null ? `exit ${exited.code}` : "exit ?"}）`
            : closed
              ? " · 已关闭"
              : alive
                ? ""
                : meta
                  ? " · 已结束"
                  : ""}
        </span>
        <div className="pty-actions">
          <button
            type="button"
            className="pty-close"
            disabled={busy}
            onClick={() => void actionRef.current?.reconnect()}
          >
            重新连接
          </button>
          <button
            type="button"
            className="pty-close pty-close--danger"
            disabled={busy || (!alive && !meta)}
            onClick={() => void actionRef.current?.end()}
          >
            结束会话
          </button>
          <button type="button" className="pty-close" onClick={onClose}>
            收起
          </button>
        </div>
      </div>
      {meta && !isLazybox ? (
        <div className="pty-warn" role="alert">
          终端未连接到 embedded lazybox
          {meta.shell ? `（当前引擎：${meta.shell}）` : ""}
        </div>
      ) : null}
      {err ? <div className="pty-err">{err}</div> : null}
      <div
        className="pty-host"
        onClick={() => {
          if (!window.getSelection()?.toString()) focusInput();
        }}
        onTouchStart={() => {
          focusInput();
        }}
      >
        <div className="pty-term" ref={hostRef} />
        <textarea
          ref={inputRef}
          className="pty-ime"
          aria-label="终端输入"
          autoCapitalize="off"
          autoCorrect="off"
          autoComplete="off"
          spellCheck={false}
          enterKeyHint="send"
          onInput={(e) => onInput(e.currentTarget)}
          onCompositionStart={() => {
            composingRef.current = true;
          }}
          onCompositionEnd={(e) => {
            composingRef.current = false;
            const text = e.data || e.currentTarget.value;
            e.currentTarget.value = "";
            if (text) queueInput(text);
            focusInput();
          }}
          onPaste={(e) => {
            e.preventDefault();
            const text = e.clipboardData?.getData("text/plain") || "";
            if (text) queueInput(text.replace(/\r?\n/g, "\r"));
          }}
        />
      </div>
      <div className="pty-status">
        <span>{meta?.cwd || ""}</span>
        <span>
          {meta?.cols && meta?.rows ? `${meta.cols}×${meta.rows}` : ""}
          {meta?.id ? ` · ${meta.id}` : ""}
        </span>
      </div>
    </div>
  );
}
