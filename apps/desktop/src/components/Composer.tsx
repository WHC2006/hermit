import { useEffect, useRef } from "react";
import type { Settings } from "@/lib/bridge";

type Props = {
  value: string;
  busy: boolean;
  settings: Settings;
  onChange: (v: string) => void;
  onSend: () => void;
  onStop: () => void;
};

export function Composer({
  value,
  busy,
  settings,
  onChange,
  onSend,
  onStop,
}: Props) {
  const ref = useRef<HTMLTextAreaElement>(null);
  useEffect(() => {
    const el = ref.current;
    if (!el) return;
    el.style.height = "0px";
    el.style.height = Math.min(200, el.scrollHeight) + "px";
  }, [value]);

  return (
    <div className="composer-wrap">
      <div className="composer">
        <textarea
          ref={ref}
          rows={2}
          placeholder="Describe what you want to build, / commands, @ files…"
          value={value}
          onChange={(e) => onChange(e.target.value)}
          onKeyDown={(e) => {
            if (e.key === "Enter" && !e.shiftKey) {
              e.preventDefault();
              if (!busy && value.trim()) onSend();
            }
          }}
        />
        <div className="composer-bar">
          <div className="composer-left">
            <span className="chip">
              <strong>{settings.model}</strong>
            </span>
            <span className="chip">
              {settings.provider} · {settings.approval}
            </span>
          </div>
          {busy ? (
            <button type="button" className="send stop" onClick={onStop}>
              Stop
            </button>
          ) : (
            <button
              type="button"
              className="send"
              disabled={!value.trim()}
              onClick={onSend}
            >
              Send
            </button>
          )}
        </div>
      </div>
    </div>
  );
}
