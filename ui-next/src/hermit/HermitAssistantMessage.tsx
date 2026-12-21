import { useEffect, useState, type ReactNode } from "react";
import {
  MarkDownRenderer,
  type AssistantMessageComponent,
  type ToolCallTimelineComponent,
  type UserMessageComponent,
} from "@openuidev/react-ui";
import {
  ASSISTANT_PLACEHOLDER,
  adoptTurn,
  argsSummary,
  chainSummary,
  formatDuration,
  getTurn,
  subscribeTimeline,
  turnDurationSec,
  type TimelineStep,
  type ToolStep,
  type TurnTimeline,
} from "./timeline";

const ZWSP = "\u200b";

const SHELL_TOOLS = new Set([
  "run_shell",
  "bash",
  "shell",
  "run_command",
  "exec",
  "terminal",
]);

const EDIT_TOOLS = new Set([
  "write",
  "write_file",
  "edit",
  "edit_file",
  "apply_patch",
  "str_replace",
  "search_replace",
  "create_file",
]);

function useTurn(messageId: string, isStreaming: boolean): TurnTimeline | undefined {
  const [, bump] = useState(0);
  useEffect(() => subscribeTimeline(() => bump((n) => n + 1)), []);
  useEffect(() => {
    if (isStreaming) adoptTurn(messageId);
  }, [messageId, isStreaming]);
  useEffect(() => {
    if (!isStreaming) return;
    const t = setInterval(() => bump((n) => n + 1), 400);
    return () => clearInterval(t);
  }, [isStreaming]);
  return getTurn(messageId);
}

function toolLabel(name: string): string {
  const n = name.toLowerCase();
  if (SHELL_TOOLS.has(n)) return "运行命令";
  if (EDIT_TOOLS.has(n)) return "编辑文件";
  return name;
}

function isShell(name: string): boolean {
  return SHELL_TOOLS.has(name.toLowerCase());
}

function isEdit(name: string): boolean {
  return EDIT_TOOLS.has(name.toLowerCase());
}

function commandFromArgs(args: Record<string, unknown>): string {
  for (const k of ["command", "cmd", "script", "code", "input"]) {
    const v = args[k];
    if (typeof v === "string" && v.trim()) return v;
  }
  return argsSummary(args, 200);
}

function pathFromArgs(args: Record<string, unknown>): string {
  for (const k of ["path", "file", "filename", "target", "uri"]) {
    const v = args[k];
    if (typeof v === "string" && v.trim()) return v;
  }
  return "";
}

function estimateDiff(step: ToolStep): { add: number; del: number } {
  const out = step.out || "";
  let add = 0;
  let del = 0;
  for (const line of out.split("\n")) {
    if (/^\+[^+]/.test(line) || line.startsWith("+ ")) add += 1;
    else if (/^-[^-]/.test(line) || line.startsWith("- ")) del += 1;
  }
  if (add === 0 && del === 0) {
    const content =
      typeof step.args.content === "string"
        ? step.args.content
        : typeof step.args.new_string === "string"
          ? step.args.new_string
          : "";
    if (content) add = Math.max(1, content.split("\n").length);
  }
  return { add, del };
}

function ThinkBlock({
  step,
  defaultOpen,
  streaming,
}: {
  step: Extract<TimelineStep, { kind: "think" }>;
  defaultOpen: boolean;
  streaming: boolean;
}): ReactNode {
  const [open, setOpen] = useState(defaultOpen);
  useEffect(() => {
    /* While the turn is streaming, keep the thinking block expanded so the
     * chain grows visibly; collapse only once the whole turn is finished. */
    if (!streaming && step.closed) setOpen(false);
    else if (streaming) setOpen(true);
  }, [step.closed, streaming]);
  if (!step.text.trim()) return null;
  /* Labels from ui-chat locale: stepProcess.thinking / done.thinking */
  const label = step.closed ? "已完成分析" : "正在分析请求";
  return (
    <div className={`hermit-think${open ? " is-open" : ""}${step.closed ? " is-done" : " is-live"}`}>
      <button
        type="button"
        className="hermit-think__head"
        aria-expanded={open}
        onClick={() => setOpen((v) => !v)}
      >
        <span className="hermit-think__ico" aria-hidden>
          {open ? "▾" : "▸"}
        </span>
        <span className="hermit-think__label">{label}</span>
        {!open && step.text ? (
          <span className="hermit-think__preview">
            {step.text.replace(/\s+/g, " ").slice(0, 72)}
            {step.text.length > 72 ? "…" : ""}
          </span>
        ) : null}
      </button>
      {open ? <pre className="hermit-think__body">{step.text}</pre> : null}
    </div>
  );
}

function RunCommandCard({ step }: { step: ToolStep }): ReactNode {
  /* Done steps start collapsed (Harness turn-process: click to expand). */
  const [open, setOpen] = useState(!step.done);
  useEffect(() => {
    if (step.done) setOpen(false);
  }, [step.done]);
  const cmd = commandFromArgs(step.args);
  const desc = step.detail || argsSummary(step.args, 72) || step.name;
  const ok = step.done ? step.exit == null || step.exit === 0 : true;
  /* locale: stepProcess.commands / done.commands */
  const label = step.done ? "执行了命令" : "正在运行命令";
  const hasOut = !!(step.out && step.out.trim());

  return (
    <div
      className={`hermit-run${ok ? "" : " is-fail"}${step.done ? " is-done" : " is-live"}`}
    >
      <button
        type="button"
        className="hermit-run__head"
        aria-expanded={open}
        onClick={() => setOpen((v) => !v)}
      >
        <span className="hermit-run__chev" aria-hidden>
          {open ? "▾" : "▸"}
        </span>
        <span className="hermit-run__label">{label}</span>
        <span className="hermit-run__dot" aria-hidden>
          ·
        </span>
        <span className="hermit-run__desc">{desc}</span>
      </button>
      {open ? (
        <div className="hermit-run__body">
          <div className="hermit-run__cmd">
            <div className="hermit-run__cmd-meta">
              <span className={`hermit-run__status${ok ? " is-ok" : " is-bad"}`} />
              <span className="hermit-run__ws">workspace</span>
              <button
                type="button"
                className="hermit-run__copy"
                onClick={(e) => {
                  e.stopPropagation();
                  void navigator.clipboard?.writeText(cmd);
                }}
              >
                复制
              </button>
            </div>
            <pre className="hermit-run__pre">{cmd || "(no command)"}</pre>
          </div>
          {hasOut ? (
            <pre className="hermit-run__out">
              {step.out}
              {step.truncated ? "\n…(截断)" : ""}
            </pre>
          ) : null}
        </div>
      ) : hasOut ? (
        <button
          type="button"
          className="hermit-run__peek"
          onClick={() => setOpen(true)}
        >
          <span aria-hidden>{"</>"}</span> 查看
        </button>
      ) : null}
    </div>
  );
}

function GenericToolCard({ step }: { step: ToolStep }): ReactNode {
  const [open, setOpen] = useState(false);
  const summary = argsSummary(step.args);
  return (
    <div
      className={`hermit-chain__item hermit-chain__item--tool${
        step.done && step.exit != null && step.exit !== 0 ? " is-fail" : ""
      }`}
    >
      <button
        type="button"
        className="hermit-chain__item-label hermit-chain__item-label--btn"
        aria-expanded={open}
        onClick={() => setOpen((v) => !v)}
      >
        <code>{toolLabel(step.name)}</code>
        <span className="hermit-chain__phase">
          {step.done
            ? step.exit != null
              ? `exit ${step.exit}`
              : "done"
            : step.phase || "…"}
        </span>
        {summary ? <span className="hermit-chain__args-sum">{summary}</span> : null}
        <span className="hermit-chain__chev">{open ? "▴" : "▾"}</span>
      </button>
      {open ? (
        <>
          {Object.keys(step.args).length > 0 ? (
            <pre className="hermit-chain__pre hermit-chain__pre--args">
              {JSON.stringify(step.args, null, 2)}
            </pre>
          ) : null}
          {step.detail ? <p className="hermit-chain__detail">{step.detail}</p> : null}
          {step.out ? (
            <pre className="hermit-chain__pre">
              {step.out}
              {step.truncated ? "\n…(截断)" : ""}
            </pre>
          ) : null}
        </>
      ) : null}
    </div>
  );
}

function StepDetail({
  step,
  streaming,
}: {
  step: TimelineStep;
  streaming: boolean;
}): ReactNode {
  if (step.kind === "think") {
    return (
      <ThinkBlock
        step={step}
        defaultOpen={streaming}
        streaming={streaming}
      />
    );
  }
  if (isShell(step.name)) return <RunCommandCard step={step} />;
  return <GenericToolCard step={step} />;
}

function FileEditStrip({ steps }: { steps: ToolStep[] }): ReactNode {
  const edits = steps.filter((s) => isEdit(s.name) && s.done);
  if (!edits.length) return null;

  if (edits.length === 1) {
    const s = edits[0];
    const path = pathFromArgs(s.args) || s.name;
    const base = path.split(/[/\\]/).pop() || path;
    const { add, del } = estimateDiff(s);
    return (
      <div className="hermit-edit">
        <span className="hermit-edit__ico" aria-hidden>
          {"</>"}
        </span>
        <div className="hermit-edit__meta">
          <div className="hermit-edit__title">已编辑 {base}</div>
          <div className="hermit-edit__diff">
            <span className="hermit-edit__add">+{add}</span>
            <span className="hermit-edit__del">-{del}</span>
          </div>
        </div>
        <span className="hermit-edit__path" title={path}>
          {path}
        </span>
      </div>
    );
  }

  let add = 0;
  let del = 0;
  for (const s of edits) {
    const d = estimateDiff(s);
    add += d.add;
    del += d.del;
  }
  return (
    <div className="hermit-edit hermit-edit--multi">
      <span className="hermit-edit__ico" aria-hidden>
        {"</>"}
      </span>
      <div className="hermit-edit__meta">
        <div className="hermit-edit__title">已编辑 {edits.length} 个文件</div>
        <div className="hermit-edit__diff">
          <span className="hermit-edit__add">+{add}</span>
          <span className="hermit-edit__del">-{del}</span>
        </div>
      </div>
      <ul className="hermit-edit__list">
        {edits.map((s) => {
          const path = pathFromArgs(s.args) || s.name;
          const d = estimateDiff(s);
          return (
            <li key={s.id}>
              <span>{path}</span>
              <span className="hermit-edit__diff">
                <span className="hermit-edit__add">+{d.add}</span>
                <span className="hermit-edit__del">-{d.del}</span>
              </span>
            </li>
          );
        })}
      </ul>
    </div>
  );
}

/**
 * Single expandable process chain — DSH-like「已完成，用时 Ns」.
 * Collapsed by default when finished; open while streaming.
 */
function ProcessChain({
  turn,
  isStreaming,
}: {
  turn: TurnTimeline;
  isStreaming: boolean;
}): ReactNode {
  const done = !isStreaming && turn.finishedAt != null;
  const [open, setOpen] = useState(isStreaming);
  useEffect(() => {
    if (isStreaming) setOpen(true);
    else if (turn.finishedAt) setOpen(false);
  }, [isStreaming, turn.finishedAt]);

  if (!turn.steps.length) return null;

  const sec = turnDurationSec(turn);
  const summary = chainSummary(turn, isStreaming);
  /* ui-chat TurnProcessNodeView: took + tabular duration; live uses step titles */
  const dur = formatDuration(sec);
  const canCollapse = turn.steps.length > 0;

  return (
    <div
      className={`hermit-chain${isStreaming ? " is-live" : ""}${done ? " is-done" : ""}${open ? " is-open" : ""}`}
    >
      <button
        type="button"
        className="hermit-chain__head"
        aria-expanded={open}
        disabled={!canCollapse}
        onClick={() => setOpen((v) => !v)}
      >
        {isStreaming ? (
          <span className="hermit-chain__title">{summary}</span>
        ) : (
          <span className="hermit-chain__title">
            已完成，用时 <span className="hermit-chain__dur">{dur}</span>
          </span>
        )}
        {!isStreaming && summary ? (
          <span className="hermit-chain__hint">{summary}</span>
        ) : (
          <span className="hermit-chain__hint" />
        )}
        {canCollapse ? (
          <span className="hermit-chain__chev" aria-hidden />
        ) : null}
      </button>
      {open ? (
        <div className="hermit-chain__body" role="region">
          {turn.steps.map((s) => (
            <StepDetail key={s.id} step={s} streaming={isStreaming} />
          ))}
        </div>
      ) : null}
    </div>
  );
}

export const HermitAssistantMessage: AssistantMessageComponent = ({
  message,
  isStreaming,
}) => {
  const turn = useTurn(message.id, isStreaming);
  const raw = typeof message.content === "string" ? message.content : "";
  const prose = raw.replaceAll(ASSISTANT_PLACEHOLDER, "").replaceAll(ZWSP, "");
  const toolSteps = (turn?.steps.filter((s) => s.kind === "tool") ??
    []) as ToolStep[];
  return (
    <div className="hermit-assistant">
      {turn ? <ProcessChain turn={turn} isStreaming={isStreaming} /> : null}
      {prose ? (
        <div className="hermit-prose">
          <MarkDownRenderer textMarkdown={prose} className="hermit-prose__md" />
        </div>
      ) : null}
      <FileEditStrip steps={toolSteps} />
    </div>
  );
};

export const HermitUserMessage: UserMessageComponent = ({ message }) => {
  const text =
    typeof message.content === "string"
      ? message.content
      : Array.isArray(message.content)
        ? message.content
            .map((p) =>
              typeof p === "string"
                ? p
                : p && typeof p === "object" && "text" in p
                  ? String((p as { text?: string }).text || "")
                  : "",
            )
            .join("")
        : String(message.content ?? "");
  return (
    <div className="hermit-user">
      <div className="hermit-user__bubble">{text}</div>
    </div>
  );
};

export const HermitToolCallTimelineNull: ToolCallTimelineComponent = () =>
  null;
