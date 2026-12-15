/** In-conversation turn timeline (think + tool steps), keyed by AG-UI assistant message id. */

export type ThinkStep = {
  kind: "think";
  id: string;
  text: string;
  closed: boolean;
};

export type ToolStep = {
  kind: "tool";
  id: string;
  name: string;
  args: Record<string, unknown>;
  phase: string;
  detail?: string;
  out: string;
  exit: number | null;
  truncated?: boolean;
  done: boolean;
};

export type TimelineStep = ThinkStep | ToolStep;

export type TurnTimeline = {
  messageId: string;
  steps: TimelineStep[];
  hadTools: boolean;
};

type Listener = () => void;

const turns = new Map<string, TurnTimeline>();
const listeners = new Set<Listener>();
/** Most recent turn — used while the assistant message first mounts. */
let latestMessageId = "";

function emit() {
  for (const l of listeners) {
    try {
      l();
    } catch {
      /* ignore */
    }
  }
}

function ensure(messageId: string): TurnTimeline {
  let t = turns.get(messageId);
  if (!t) {
    t = { messageId, steps: [], hadTools: false };
    turns.set(messageId, t);
  }
  latestMessageId = messageId;
  return t;
}

/** Writes always hit the active (possibly re-keyed) turn. */
function active(messageId: string): TurnTimeline {
  if (latestMessageId && turns.has(latestMessageId))
    return turns.get(latestMessageId)!;
  return ensure(messageId);
}

export function beginTurn(messageId: string): void {
  turns.set(messageId, { messageId, steps: [], hadTools: false });
  latestMessageId = messageId;
  emit();
}

/**
 * OpenUI's processStreamedMessage assigns its own assistant message id, which
 * differs from the AG-UI messageId we emit. Re-key the active turn onto the
 * rendered message when HermitAssistantMessage mounts while streaming.
 */
export function adoptTurn(openUiMessageId: string): void {
  if (!openUiMessageId) return;
  if (latestMessageId === openUiMessageId) return;
  const prev = latestMessageId ? turns.get(latestMessageId) : undefined;
  if (prev) {
    turns.delete(latestMessageId);
    prev.messageId = openUiMessageId;
    turns.set(openUiMessageId, prev);
  } else if (!turns.has(openUiMessageId)) {
    turns.set(openUiMessageId, {
      messageId: openUiMessageId,
      steps: [],
      hadTools: false,
    });
  }
  latestMessageId = openUiMessageId;
  emit();
}

export function appendThink(messageId: string, delta: string): void {
  if (!delta) return;
  const t = active(messageId);
  const last = t.steps[t.steps.length - 1];
  if (last && last.kind === "think" && !last.closed) {
    last.text += delta;
  } else {
    t.steps.push({
      kind: "think",
      id: crypto.randomUUID(),
      text: delta,
      closed: false,
    });
  }
  emit();
}

export function endThink(messageId: string): void {
  const t = turns.get(latestMessageId) ?? turns.get(messageId);
  if (!t) return;
  const last = t.steps[t.steps.length - 1];
  if (last && last.kind === "think") last.closed = true;
  emit();
}

function asArgs(raw: unknown): Record<string, unknown> {
  if (raw && typeof raw === "object" && !Array.isArray(raw))
    return raw as Record<string, unknown>;
  return {};
}

export function upsertTool(
  messageId: string,
  ev: {
    id?: unknown;
    name?: unknown;
    args?: unknown;
    phase?: unknown;
    detail?: unknown;
  },
): void {
  const t = active(messageId);
  t.hadTools = true;
  const id = String(ev.id || "");
  let step = id
    ? (t.steps.find((s) => s.kind === "tool" && s.id === id) as
        | ToolStep
        | undefined)
    : undefined;
  if (!step) {
    step = {
      kind: "tool",
      id: id || crypto.randomUUID(),
      name: String(ev.name || "tool"),
      args: asArgs(ev.args),
      phase: String(ev.phase || "run"),
      out: "",
      exit: null,
      done: false,
    };
    t.steps.push(step);
  }
  if (ev.phase) step.phase = String(ev.phase);
  if (ev.name) step.name = String(ev.name);
  if (ev.args) step.args = asArgs(ev.args);
  if (ev.detail) step.detail = String(ev.detail);
  if (step.phase === "done") step.done = true;
  endThink(messageId);
  emit();
}

export function applyToolResult(
  messageId: string,
  ev: {
    id?: unknown;
    name?: unknown;
    args?: unknown;
    out?: unknown;
    exit?: unknown;
    truncated?: unknown;
    bytes?: unknown;
  },
): void {
  const t = active(messageId);
  t.hadTools = true;
  const id = String(ev.id || "");
  let step = id
    ? (t.steps.find((s) => s.kind === "tool" && s.id === id) as
        | ToolStep
        | undefined)
    : undefined;
  if (!step) {
    step = {
      kind: "tool",
      id: id || crypto.randomUUID(),
      name: String(ev.name || "tool"),
      args: asArgs(ev.args),
      phase: "done",
      out: "",
      exit: null,
      done: true,
    };
    t.steps.push(step);
  }
  step.out = typeof ev.out === "string" ? ev.out : String(ev.out ?? "");
  step.exit = typeof ev.exit === "number" ? ev.exit : null;
  step.truncated = !!ev.truncated;
  step.done = true;
  step.phase = "done";
  if (ev.name) step.name = String(ev.name);
  endThink(messageId);
  emit();
}

export function getTurn(messageId: string): TurnTimeline | undefined {
  return turns.get(messageId) ?? (messageId === latestMessageId ? turns.get(latestMessageId) : undefined);
}

export function getLatestTurn(): TurnTimeline | undefined {
  return latestMessageId ? turns.get(latestMessageId) : undefined;
}

export function subscribeTimeline(listener: Listener): () => void {
  listeners.add(listener);
  return () => listeners.delete(listener);
}

/** Summarize tool args for the collapsed row. */
export function argsSummary(args: Record<string, unknown>, max = 96): string {
  const keys = Object.keys(args);
  if (!keys.length) return "";
  const parts = keys.slice(0, 4).map((k) => {
    const v = args[k];
    const s = typeof v === "string" ? v : JSON.stringify(v);
    return `${k}=${(s || "").slice(0, 40)}`;
  });
  let out = parts.join(" · ");
  if (out.length > max) out = out.slice(0, max - 1) + "…";
  return out;
}
