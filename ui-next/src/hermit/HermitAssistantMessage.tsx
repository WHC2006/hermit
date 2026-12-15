import { useEffect, useState, type ReactNode } from "react";
import {
  MarkDownRenderer,
  type AssistantMessageComponent,
  type ToolCallTimelineComponent,
} from "@openuidev/react-ui";
import {
  adoptTurn,
  argsSummary,
  getLatestTurn,
  getTurn,
  subscribeTimeline,
  type TimelineStep,
  type TurnTimeline,
} from "./timeline";

const ZWSP = "\u200b";

function useTurn(messageId: string, isStreaming: boolean): TurnTimeline | undefined {
  const [, bump] = useState(0);
  useEffect(() => subscribeTimeline(() => bump((n) => n + 1)), []);
  useEffect(() => {
    if (isStreaming) adoptTurn(messageId);
  }, [messageId, isStreaming]);
  return getTurn(messageId) ?? getLatestTurn();
}

function ThinkBlock({
  text,
  live,
  defaultOpen,
}: {
  text: string;
  live: boolean;
  defaultOpen: boolean;
}) {
  const [open, setOpen] = useState(defaultOpen || live);
  useEffect(() => {
    if (live) setOpen(true);
  }, [live]);
  if (!text.trim()) return null;
  return (
    <div className={`hermit-step hermit-step--think${live ? " is-live" : ""}`}>
      <button
        type="button"
        className="hermit-step__head"
        aria-expanded={open}
        onClick={() => setOpen((v) => !v)}
      >
        <span className="hermit-step__label">
          {live ? "思考中…" : "思考"}
        </span>
        <span className="hermit-step__meta">{text.length} 字</span>
      </button>
      {open ? (
        <pre className="hermit-step__body hermit-step__body--think">{text}</pre>
      ) : null}
    </div>
  );
}

function ToolBlock({
  step,
  live,
}: {
  step: Extract<TimelineStep, { kind: "tool" }>;
  live: boolean;
}) {
  const [open, setOpen] = useState(false);
  const summary = argsSummary(step.args);
  const running = live && !step.done;
  return (
    <div
      className={`hermit-step hermit-step--tool${running ? " is-live" : ""}${
        step.done && step.exit != null && step.exit !== 0 ? " is-fail" : ""
      }`}
    >
      <button
        type="button"
        className="hermit-step__head"
        aria-expanded={open}
        onClick={() => setOpen((v) => !v)}
      >
        <span className="hermit-step__label">
          <code>{step.name}</code>
          <span className="hermit-step__phase">{step.phase || (step.done ? "done" : "…")}</span>
        </span>
        <span className="hermit-step__meta">
          {step.done
            ? step.exit != null
              ? `exit ${step.exit}`
              : "完成"
            : running
              ? "运行中"
              : step.phase}
          {summary ? ` · ${summary}` : ""}
        </span>
      </button>
      {open ? (
        <div className="hermit-step__body">
          {Object.keys(step.args).length > 0 ? (
            <pre className="hermit-step__args">
              {JSON.stringify(step.args, null, 2)}
            </pre>
          ) : null}
          {step.detail ? (
            <p className="hermit-step__detail">{step.detail}</p>
          ) : null}
          {step.out ? (
            <pre className="hermit-step__out">
              {step.out}
              {step.truncated ? "\n…(截断)" : ""}
            </pre>
          ) : step.done ? (
            <p className="hermit-step__detail muted">（无输出）</p>
          ) : null}
        </div>
      ) : null}
    </div>
  );
}

function TurnRail({
  turn,
  isStreaming,
}: {
  turn: TurnTimeline;
  isStreaming: boolean;
}): ReactNode {
  if (!turn.steps.length) return null;
  const last = turn.steps[turn.steps.length - 1];
  return (
    <div className="hermit-turn-rail" aria-label="思考与工具">
      {turn.steps.map((s, i) => {
        const live = isStreaming && s === last;
        if (s.kind === "think") {
          return (
            <ThinkBlock
              key={s.id}
              text={s.text}
              live={live && !s.closed}
              defaultOpen={i === turn.steps.length - 1 && isStreaming}
            />
          );
        }
        return <ToolBlock key={s.id} step={s} live={live} />;
      })}
    </div>
  );
}

/**
 * Assistant bubble: in-conversation think/tool timeline + prose only.
 * Native OpenUI ToolCallTimeline is suppressed — Hermit SSE is not AG-UI tools.
 */
export const HermitAssistantMessage: AssistantMessageComponent = ({
  message,
  isStreaming,
}) => {
  const turn = useTurn(message.id, isStreaming);
  const raw = typeof message.content === "string" ? message.content : "";
  const prose = raw.replaceAll(ZWSP, "");
  return (
    <div className="hermit-assistant">
      {turn ? <TurnRail turn={turn} isStreaming={isStreaming} /> : null}
      {prose ? (
        <div className="hermit-prose">
          <MarkDownRenderer
            textMarkdown={prose}
            className="hermit-prose__md"
          />
        </div>
      ) : null}
    </div>
  );
};

/** Hide OpenUI's AG-UI tool timeline; we render Hermit's own rail. */
export const HermitToolCallTimelineNull: ToolCallTimelineComponent = () =>
  null;
