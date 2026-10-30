import type { ChatItem } from "@/lib/bridge";
import ReactMarkdown from "react-markdown";
import remarkGfm from "remark-gfm";

type Props = { items: ChatItem[] };

export function Transcript({ items }: Props) {
  if (items.length === 0) {
    return (
      <div className="transcript">
        <div className="empty">
          <h2>Meet Hermit</h2>
          <p>
            Local coding agent — read and edit your workspace, run commands with
            approval, keep sessions on disk. Describe a task to begin.
          </p>
        </div>
      </div>
    );
  }
  return (
    <div className="transcript">
      {items.map((it) => {
        if (it.kind === "user") {
          return (
            <div className="msg user" key={it.id}>
              <div className="msg-role">You</div>
              <div className="bubble">{it.text}</div>
            </div>
          );
        }
        if (it.kind === "assistant") {
          return (
            <div className="msg assistant" key={it.id}>
              <div className="msg-role">Hermit</div>
              <div className="bubble">
                <ReactMarkdown remarkPlugins={[remarkGfm]}>{it.text}</ReactMarkdown>
              </div>
            </div>
          );
        }
        if (it.kind === "thought") {
          return (
            <details className="thought" key={it.id}>
              <summary>Thought for a while</summary>
              <div className="thought-body">{it.text}</div>
            </details>
          );
        }
        return (
          <div className="tool-card" key={it.id}>
            <div className="tool-head">
              <span className="dot" />
              <span className="name">{it.name}</span>
              <span className="status">{it.status}</span>
            </div>
            {it.detail ? <div className="tool-body">{it.detail}</div> : null}
          </div>
        );
      })}
    </div>
  );
}
