import { useEffect, useRef, useState } from "react";
import type { ChatItem } from "@/lib/bridge";
import { isShellTool } from "@/lib/bridge";
import ReactMarkdown from "react-markdown";
import remarkGfm from "remark-gfm";
import chat from "@/dsh/chat/ChatView.module.css";
import msg from "@/dsh/chat/MessageItem.module.css";
import md from "@/dsh/chat/AssistantMarkdown.module.css";
import reason from "@/dsh/chat/ReasoningRow.module.css";
import tool from "@/dsh/chat/GenericCommandCard.module.css";

type Props = { items: ChatItem[]; busy: boolean };

function fmtTs(ts?: number): string {
  if (!ts) return "";
  const d = new Date(ts);
  const p = (n: number) => String(n).padStart(2, "0");
  return `${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}`;
}

export function Transcript({ items, busy }: Props) {
  const scroller = useRef<HTMLDivElement>(null);
  const [follow, setFollow] = useState(true);
  const [showJump, setShowJump] = useState(false);

  useEffect(() => {
    if (!follow) return;
    const el = scroller.current;
    if (!el) return;
    el.scrollTop = el.scrollHeight;
  }, [items, busy, follow]);

  return (
    <div className={chat.frame}>
      <div className={chat.root} data-chat-following-tail={follow || undefined}>
        <div
          className={chat.scroll}
          ref={scroller}
          onScroll={() => {
            const el = scroller.current;
            if (!el) return;
            const atBottom =
              el.scrollHeight - el.scrollTop - el.clientHeight < 48;
            setFollow(atBottom);
            setShowJump(!atBottom);
          }}
        >
          <div className={chat.column}>
            {items.map((it) => {
              if (it.kind === "user") {
                return (
                  <div className={msg.userRow} key={it.id}>
                    <div className={msg.userStack}>
                      <div className="hermit-user-bubble">{it.text}</div>
                      {it.ts ? (
                        <div className={msg.referenceSummary}>{fmtTs(it.ts)}</div>
                      ) : null}
                    </div>
                  </div>
                );
              }
              if (it.kind === "assistant") {
                return (
                  <div className={md.root} key={it.id}>
                    <div className={md.body}>
                      <ReactMarkdown remarkPlugins={[remarkGfm]}>
                        {it.text}
                      </ReactMarkdown>
                      {busy && items[items.length - 1]?.id === it.id ? (
                        <span className="hermit-cursor" aria-hidden />
                      ) : null}
                    </div>
                    <div className={md.actions}>
                      {it.ts ? <span>{fmtTs(it.ts)}</span> : null}
                      <button
                        type="button"
                        className="hermit-toolbar-btn"
                        onClick={() =>
                          void navigator.clipboard?.writeText(it.text)
                        }
                      >
                        复制
                      </button>
                    </div>
                  </div>
                );
              }
              if (it.kind === "thought") {
                return (
                  <details
                    className={reason.root}
                    key={it.id}
                    open={busy}
                    data-expanded={busy || undefined}
                    data-preview
                  >
                    <summary className={reason.row}>
                      <span className={reason.leading}>✦</span>
                      <span className={reason.title}>Thought</span>
                      <span className={reason.separator} />
                      <span className={reason.summary}>
                        <span className={reason.summaryText}>
                          {firstLine(it.text)}
                        </span>
                      </span>
                    </summary>
                    <div className={reason.thinkBody}>
                      <pre style={{ margin: 0, whiteSpace: "pre-wrap" }}>
                        {it.text}
                      </pre>
                    </div>
                  </details>
                );
              }
              return <ToolCard key={it.id} item={it} />;
            })}
          </div>
        </div>
      </div>
      {showJump ? (
        <button
          type="button"
          className="hermit-toolbar-btn"
          style={{
            position: "absolute",
            bottom: 16,
            left: "50%",
            transform: "translateX(-50%)",
            background: "var(--dsw-alias-bg-layer-2)",
            boxShadow: "var(--dsw-elevation-soft)",
          }}
          onClick={() => {
            setFollow(true);
            setShowJump(false);
            const el = scroller.current;
            if (el) el.scrollTop = el.scrollHeight;
          }}
        >
          Jump to latest
        </button>
      ) : null}
    </div>
  );
}

function firstLine(s: string) {
  return s.split("\n").find((l) => l.trim())?.slice(0, 80) ?? "";
}

function ToolCard({ item }: { item: Extract<ChatItem, { kind: "tool" }> }) {
  const shell = isShellTool(item.name);
  return (
    <details
      className={tool.root}
      open={item.status === "running"}
      data-error={
        item.status === "error" || item.status === "denied" || undefined
      }
    >
      <summary
        style={{ display: "flex", alignItems: "center", cursor: "pointer" }}
      >
        <span className={tool.leading}>{shell ? "$" : "⚙"}</span>
        <span className={tool.title}>{item.name}</span>
        <span className={tool.separator} />
        <span
          className={tool.summary}
          data-error={
            item.status === "error" || item.status === "denied" || undefined
          }
        >
          {item.detail || item.status}
        </span>
      </summary>
      {(item.output || item.detail) && (
        <pre
          className={tool.body}
          data-error={
            item.status === "error" || item.status === "denied" || undefined
          }
        >
          {item.output || item.detail}
        </pre>
      )}
    </details>
  );
}
