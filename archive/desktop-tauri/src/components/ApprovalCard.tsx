import { useEffect, useRef } from "react";
import type { ConsentRequest } from "@/lib/bridge";
import appr from "@/dsh/approval/ApprovalPanel.module.css";

type Answer = "deny" | "once" | "always_tool" | "always_prefix";

type Props = {
  req: ConsentRequest;
  onAnswer: (a: Answer) => void;
};

export function ApprovalCard({ req, onAnswer }: Props) {
  const rootRef = useRef<HTMLDivElement>(null);

  useEffect(() => {
    rootRef.current?.focus();
  }, [req.id]);

  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      if (e.defaultPrevented || e.ctrlKey || e.metaKey || e.altKey) return;
      if (e.isComposing || e.keyCode === 229) return;
      if (e.key === "Enter") {
        e.preventDefault();
        onAnswer("once");
      } else if (e.key === "Escape") {
        e.preventDefault();
        onAnswer("deny");
      }
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, [onAnswer, req.id]);

  return (
    <div className={appr.root}>
      <div
        className={appr.card}
        ref={rootRef}
        tabIndex={-1}
        role="group"
        aria-label={`Allow ${req.tool}?`}
      >
        <div className={appr.strip}>Waiting for approval</div>
        <div className={appr.body}>
          <div className={appr.headline}>Allow {req.tool}?</div>
          <pre className={appr.command}>{req.detail}</pre>
          {req.preview ? <pre className={appr.command}>{req.preview}</pre> : null}
        </div>
        <div className={appr.actionRow}>
          <button
            type="button"
            className={`${appr.reject || ""} hermit-toolbar-btn`}
            onClick={() => onAnswer("deny")}
          >
            Reject
          </button>
          <button
            type="button"
            className="hermit-toolbar-btn"
            onClick={() => onAnswer("always_prefix")}
          >
            Always prefix
          </button>
          <button
            type="button"
            className="hermit-toolbar-btn"
            onClick={() => onAnswer("always_tool")}
          >
            Always tool
          </button>
          <button
            type="button"
            className="hermit-send"
            style={{ width: "auto", padding: "0 14px", borderRadius: 8 }}
            onClick={() => onAnswer("once")}
          >
            Allow once
          </button>
        </div>
      </div>
    </div>
  );
}
