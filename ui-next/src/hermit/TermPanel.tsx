import { useEffect, useRef, useState } from "react";
import { hermitApi } from "./api";
import { hermitEvents } from "./events";
import { createTerm, decodeB64, type TermHandle } from "./term";

type Props = { onClose: () => void };

export function TermPanel({ onClose }: Props) {
  const hostRef = useRef<HTMLDivElement | null>(null);
  const termRef = useRef<TermHandle | null>(null);
  const idRef = useRef<string | null>(null);
  const aliveRef = useRef(false);
  const [shell, setShell] = useState("");
  const [err, setErr] = useState("");
  const [alive, setAlive] = useState(false);

  useEffect(() => {
    const host = hostRef.current;
    if (!host) return;
    const term = createTerm(host);
    termRef.current = term;
    let closed = false;

    const open = async () => {
      try {
        const m = term.measure();
        term.resize(m.cols, m.rows);
        const r = await hermitApi.ptyOpen(term.cols, term.rows);
        if (closed) {
          if (r.id) void hermitApi.ptyClose(r.id);
          return;
        }
        idRef.current = r.id || null;
        setShell(r.shell || "");
        aliveRef.current = true;
        setAlive(true);
        setErr("");
        term.focus();
      } catch (e) {
        setErr(e instanceof Error ? e.message : String(e));
        aliveRef.current = false;
        setAlive(false);
      }
    };
    void open();

    const onKey = (e: KeyboardEvent) => {
      const id = idRef.current;
      if (!id || !aliveRef.current) return;
      if (e.ctrlKey && e.key === "c" && !e.altKey && !e.metaKey) {
        /* let Ctrl+C through as interrupt */
      }
      let data = "";
      if (e.key === "Enter") data = "\r";
      else if (e.key === "Backspace") data = "\u007f";
      else if (e.key === "Tab") data = "\t";
      else if (e.key === "Escape") data = "\u001b";
      else if (e.key === "ArrowUp") data = "\u001b[A";
      else if (e.key === "ArrowDown") data = "\u001b[B";
      else if (e.key === "ArrowRight") data = "\u001b[C";
      else if (e.key === "ArrowLeft") data = "\u001b[D";
      else if (e.key.length === 1 && !e.ctrlKey && !e.altKey && !e.metaKey)
        data = e.key;
      else if (e.ctrlKey && e.key.length === 1) {
        const code = e.key.toUpperCase().charCodeAt(0) - 64;
        if (code >= 1 && code <= 26) data = String.fromCharCode(code);
      }
      if (!data) return;
      e.preventDefault();
      void hermitApi.ptyInput(id, data).catch(() => {});
    };
    term.el.addEventListener("keydown", onKey);

    const onResize = () => {
      const id = idRef.current;
      if (!id) return;
      const m = term.measure();
      if (m.cols === term.cols && m.rows === term.rows) return;
      term.resize(m.cols, m.rows);
      void hermitApi.ptyResize(id, term.cols, term.rows).catch(() => {});
    };
    window.addEventListener("resize", onResize);

    const unsub = hermitEvents().subscribe((ev) => {
      const t = String(ev.type || "");
      const id = idRef.current;
      if (!id) return;
      if (t === "pty_out" && String(ev.id || "") === id) {
        const b64 = typeof ev.b64 === "string" ? ev.b64 : "";
        const text =
          typeof ev.text === "string" ? ev.text : decodeB64(b64);
        term.feed(text);
      } else if (t === "pty_exit" && String(ev.id || "") === id) {
        aliveRef.current = false;
        setAlive(false);
        term.feed(
          `\r\n[process exited ${ev.code != null ? ev.code : "?"}]\r\n`,
        );
        idRef.current = null;
      }
    });

    return () => {
      closed = true;
      unsub();
      window.removeEventListener("resize", onResize);
      term.el.removeEventListener("keydown", onKey);
      const id = idRef.current;
      idRef.current = null;
      aliveRef.current = false;
      if (id) void hermitApi.ptyClose(id).catch(() => {});
      term.destroy();
      termRef.current = null;
    };
  }, []);

  return (
    <div className="pty-layer" role="dialog" aria-label="终端">
      <div className="pty-chrome">
        <span className="pty-title">
          终端{shell ? ` · ${shell}` : ""}
          {alive ? "" : " · 已结束"}
        </span>
        <button type="button" className="pty-close" onClick={onClose}>
          关闭
        </button>
      </div>
      {err ? <div className="pty-err">{err}</div> : null}
      <div className="pty-host" ref={hostRef} />
    </div>
  );
}
