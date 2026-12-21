import { useLayoutEffect, useRef, useState } from "react";
import { useThread } from "@openuidev/react-ui";
import { attachUrl, isNativeEngine } from "./api";

export type HermitPending = {
  label: string;
  rel?: string;
  isImage?: boolean;
};

const APPROVALS = [
  { id: "ask", hint: "每次询问" },
  { id: "auto", hint: "自动放行" },
  { id: "yolo", hint: "完全放行" },
] as const;

type ApprovalId = (typeof APPROVALS)[number]["id"];

type Props = {
  variant: "welcome" | "thread";
  pending: HermitPending[];
  uploading: boolean;
  busy: boolean;
  approval: string;
  onSetApproval: (next: ApprovalId) => void;
  onUpload: (files: File[]) => void;
  onClearAttachments: () => void;
  placeholder?: string;
};

/**
 * Hermit's own composer surface, rendered through AgentInterface's composer
 * slot and welcome slot. It keeps OpenUI's thread store (processMessage /
 * cancelMessage) but adds the bottom-left attach button and the ask/auto/yolo
 * approval switch that the stock composer has no slot for.
 */
export function HermitComposer({
  variant,
  pending,
  uploading,
  busy,
  approval,
  onSetApproval,
  onUpload,
  onClearAttachments,
  placeholder = "输入消息，或用 @ 关联文件与对话",
}: Props) {
  const [text, setText] = useState("");
  const inputRef = useRef<HTMLTextAreaElement | null>(null);
  const fileRef = useRef<HTMLInputElement | null>(null);
  const processMessage = useThread((s) => s.processMessage);
  const cancelMessage = useThread((s) => s.cancelMessage);
  const isRunning = useThread((s) => s.isRunning);
  const isLoadingMessages = useThread((s) => s.isLoadingMessages);
  const current = (
    APPROVALS.some((a) => a.id === approval) ? approval : "auto"
  ) as ApprovalId;
  const native = isNativeEngine();

  useLayoutEffect(() => {
    const el = inputRef.current;
    if (!el) return;
    el.style.height = "0px";
    el.style.height = `${Math.max(el.scrollHeight, 32)}px`;
  }, [text]);

  const submit = () => {
    const content = text.trim();
    if (!content || isRunning || isLoadingMessages) return;
    void processMessage({ role: "user", content: text });
    setText("");
  };

  return (
    <div
      className={`hermit-composer hermit-composer--${variant}`}
      data-drafting={text.length > 0 || undefined}
      onClick={(e) => {
        const t = e.target as HTMLElement | null;
        if (!t?.closest?.("button, a, [role='button'], select, input")) {
          inputRef.current?.focus();
        }
      }}
    >
      <div className="openui-agent-thread-composer__input-wrapper hermit-composer__card">
        {pending.length ? (
          <div className="hermit-pending" aria-label="待发送附件">
            {pending.map((p, i) => (
              <span
                className="hermit-pending__chip"
                key={`${p.rel || p.label}-${i}`}
                title={p.rel || p.label}
              >
                {p.isImage && p.rel && !native ? (
                  <img src={attachUrl(p.rel)} alt="" />
                ) : (
                  <span className="hermit-pending__ico" aria-hidden>
                    {p.isImage ? "▧" : "▤"}
                  </span>
                )}
                <span className="hermit-pending__label">
                  {p.label || p.rel || "附件"}
                </span>
              </span>
            ))}
            <button
              type="button"
              className="hermit-pending__clear"
              disabled={busy || uploading}
              onClick={onClearAttachments}
            >
              清空
            </button>
          </div>
        ) : null}
        <textarea
          ref={inputRef}
          className="openui-agent-thread-composer__input"
          value={text}
          rows={1}
          placeholder={placeholder}
          aria-label="消息输入框"
          onChange={(e) => setText(e.target.value)}
          onKeyDown={(e) => {
            if (
              e.key === "Enter" &&
              !e.shiftKey &&
              !e.nativeEvent.isComposing &&
              e.keyCode !== 229
            ) {
              e.preventDefault();
              submit();
            }
          }}
        />
        <div className="hermit-composer__bar">
          <div className="hermit-composer__tools">
            <button
              type="button"
              className={`hermit-composer__attach${uploading ? " is-busy" : ""}`}
              disabled={busy || uploading}
              aria-label="添加文件或图片"
              title="添加文件或图片（图片 / PDF / 文本）"
              onClick={() => fileRef.current?.click()}
            >
              <svg
                width="16"
                height="16"
                viewBox="0 0 24 24"
                fill="none"
                stroke="currentColor"
                strokeWidth="1.8"
                strokeLinecap="round"
                strokeLinejoin="round"
                aria-hidden
              >
                <path d="M21.4 11.1l-8.6 8.6a5.5 5.5 0 0 1-7.8-7.8l8.7-8.7a3.7 3.7 0 0 1 5.2 5.2l-8.7 8.7a1.9 1.9 0 0 1-2.6-2.6l8-8" />
              </svg>
              <span>{uploading ? "上传中…" : "添加"}</span>
            </button>
            <input
              ref={fileRef}
              type="file"
              multiple
              accept="image/*,.pdf,text/*"
              style={{ display: "none" }}
              onChange={(e) => {
                const files = Array.from(e.target.files || []);
                e.target.value = "";
                if (files.length) onUpload(files);
              }}
            />
            <div
              className="hermit-approval"
              role="group"
              aria-label="审批模式"
              title="审批模式（Shift+Tab 也可循环切换）"
            >
              {APPROVALS.map((a) => (
                <button
                  key={a.id}
                  type="button"
                  className={current === a.id ? "is-on" : ""}
                  aria-pressed={current === a.id}
                  title={`${a.id} — ${a.hint}`}
                  onClick={() => onSetApproval(a.id)}
                >
                  {a.id}
                </button>
              ))}
            </div>
          </div>
          <div className="openui-agent-thread-composer__action-bar hermit-composer__send-wrap">
            <button
              type="button"
              className="openui-agent-thread-composer__submit-button hermit-composer__send"
              onClick={isRunning ? cancelMessage : submit}
              disabled={!isRunning && (!text.trim() || isLoadingMessages)}
              aria-label={isRunning ? "停止生成" : "发送消息"}
              title={isRunning ? "停止生成" : "发送"}
            >
              {isRunning ? (
                <svg
                  width="14"
                  height="14"
                  viewBox="0 0 24 24"
                  fill="currentColor"
                  aria-hidden
                >
                  <rect x="5" y="5" width="14" height="14" rx="2" />
                </svg>
              ) : (
                <svg
                  width="15"
                  height="15"
                  viewBox="0 0 24 24"
                  fill="none"
                  stroke="currentColor"
                  strokeWidth="2.2"
                  strokeLinecap="round"
                  strokeLinejoin="round"
                  aria-hidden
                >
                  <path d="M12 19V5M5.5 11.5L12 5l6.5 6.5" />
                </svg>
              )}
            </button>
          </div>
        </div>
      </div>
    </div>
  );
}
