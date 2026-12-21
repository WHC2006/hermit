/** In-conversation turn timeline derived from the unified trace store.
 *
 * Nothing is stored twice: live think/tool steps come from trace.ts's live
 * turn, history comes from the /api/trajectory projection (keyed by message
 * index `a-<i>` used by storage.ts). Message bindings only remember which AG-UI
 * message id is streaming the current run.
 */
import {
  displayTurns,
  getTraceState,
  subscribeTrace,
  type TrajectoryRecord,
  type TrajectoryTurn,
  type LiveTurn,
} from "./trace";

/** Prefix injected into the AG-UI assistant stream so OpenUI keeps the
 *  streaming answer mounted (`hasLangSyntax` gate in InterleavedTurn) before
 *  the first prose token. Stripped before Markdown rendering. */
export const ASSISTANT_PLACEHOLDER = "root = \u200b";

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
  startedAt: number;
  finishedAt: number | null;
};

type Listener = () => void;
type Binding = {
  runId?: number;
  turn?: number;
  startedAt: number;
  endedAt?: number;
  finished?: boolean;
};

const listeners = new Set<Listener>();
const bindings = new Map<string, Binding>();
const derivedCache = new Map<string, TurnTimeline>();
let activeMessageId = "";
let active: (Binding & { messageId: string }) | null = null;
let traceSubscribed = false;

function emit() {
  for (const l of [...listeners]) {
    try {
      l();
    } catch {
      /* ignore */
    }
  }
}

function ensureTraceBridge() {
  if (traceSubscribed) return;
  traceSubscribed = true;
  subscribeTrace(() => {
    const st = getTraceState();
    if (st.live) syncBindingsFromLive(st.live);
    /* Refresh cached finished/derived turns before notifying subscribers. */
    if (activeMessageId) {
      const d = deriveForMessage(activeMessageId);
      if (d && (d.steps.length || derivedCache.has(activeMessageId)))
        derivedCache.set(activeMessageId, d);
    }
    for (const [mid, b] of bindings) {
      if (mid === activeMessageId) continue;
      const d = deriveForMessage(mid);
      if (d && (d.steps.length || derivedCache.has(mid)))
        derivedCache.set(mid, d);
      void b;
    }
    emit();
  });
}

function syncBindingsFromLive(live: LiveTurn) {
  if (!activeMessageId || !active) return;
  if (active.runId == null && live.runId) {
    active.runId = live.runId;
    active.turn = live.turn;
    bindings.set(activeMessageId, {
      runId: active.runId,
      turn: active.turn,
      startedAt: active.startedAt,
      endedAt: active.endedAt,
      finished: active.finished,
    });
  }
  if (active.runId === live.runId && !active.turn) {
    active.turn = live.turn;
    const b = bindings.get(activeMessageId);
    if (b) b.turn = live.turn;
  }
}

export function beginTurn(messageId: string): void {
  ensureTraceBridge();
  activeMessageId = messageId;
  active = { messageId, startedAt: Date.now() };
  bindings.set(messageId, {
    startedAt: active.startedAt,
  });
  derivedCache.delete(messageId);
  emit();
}

/** Bind the server run_id (from POST /api/turn) to the streaming message. */
export function bindRun(messageId: string, runId: number): void {
  ensureTraceBridge();
  const now = Date.now();
  if (active && active.messageId === messageId) {
    active.runId = runId;
    bindings.set(messageId, {
      runId,
      turn: active.turn,
      startedAt: active.startedAt,
      endedAt: active.endedAt,
      finished: active.finished,
    });
  } else if (!bindings.has(messageId)) {
    bindings.set(messageId, { runId, startedAt: now });
  }
  emit();
}

/**
 * OpenUI's processStreamedMessage assigns its own assistant message id, which
 * differs from the AG-UI messageId we emit. Re-key the active turn onto the
 * rendered message when HermitAssistantMessage mounts while streaming.
 */
export function adoptTurn(openUiMessageId: string): void {
  if (!openUiMessageId || activeMessageId === openUiMessageId) return;
  ensureTraceBridge();
  const prevId = activeMessageId;
  if (prevId) {
    const b = bindings.get(prevId);
    if (b) {
      bindings.delete(prevId);
      bindings.set(openUiMessageId, b);
    }
    const old = derivedCache.get(prevId);
    if (old) {
      derivedCache.delete(prevId);
      derivedCache.set(openUiMessageId, { ...old, messageId: openUiMessageId });
    }
    if (active) active.messageId = openUiMessageId;
  } else if (!bindings.has(openUiMessageId)) {
    bindings.set(openUiMessageId, { startedAt: Date.now() });
  }
  activeMessageId = openUiMessageId;
  emit();
}

export function finishTurn(messageId?: string): void {
  const mid = messageId || activeMessageId;
  const b = mid ? bindings.get(mid) : undefined;
  if (b) {
    b.finished = true;
    b.endedAt = b.endedAt ?? Date.now();
  }
  if (active && (!mid || active.messageId === mid)) {
    active.finished = true;
    active.endedAt = active.endedAt ?? Date.now();
  }
  emit();
}

/* These used to own the side store; SSE events now update trace.ts directly.
 * Kept as compatibility no-ops for callers outside this module. */
export function appendThink(_messageId: string, _delta: string): void {}
export function endThink(_messageId: string): void {}
export function upsertTool(_messageId: string, _ev: unknown): void {}
export function applyToolResult(_messageId: string, _ev: unknown): void {}

function asArgs(raw: unknown, rawText?: string | null): Record<string, unknown> {
  if (raw && typeof raw === "object" && !Array.isArray(raw))
    return raw as Record<string, unknown>;
  if (typeof raw === "string" && raw.trim()) {
    try {
      const parsed = JSON.parse(raw);
      if (parsed && typeof parsed === "object" && !Array.isArray(parsed))
        return parsed as Record<string, unknown>;
    } catch {
      /* not JSON */
    }
  }
  if (rawText) {
    try {
      const parsed = JSON.parse(rawText);
      if (parsed && typeof parsed === "object" && !Array.isArray(parsed))
        return parsed as Record<string, unknown>;
    } catch {
      /* not JSON */
    }
  }
  return {};
}

function buildTimeline(
  messageId: string,
  records: TrajectoryRecord[],
  startedAt: number,
  finishedAt: number | null,
): TurnTimeline {
  const steps: TimelineStep[] = [];
  let hadTools = false;
  for (const r of records) {
    if (r.kind === "reasoning") {
      if (!r.text) continue;
      const id = r.id || `think-${steps.length}`;
      const open = !!r.running || r.status === "live";
      const prev = steps[steps.length - 1];
      if (prev && prev.kind === "think" && prev.id === id) {
        prev.text = r.text;
        prev.closed = !open;
      } else {
        steps.push({ kind: "think", id, text: r.text, closed: !open });
      }
    } else if (r.kind === "tool") {
      hadTools = true;
      const id = r.call_id || r.id || `tool-${steps.length}`;
      const open = !!r.running || r.status === "running" || r.status === "live";
      const step: ToolStep = {
        kind: "tool",
        id,
        name: r.name || "tool",
        args: asArgs(r.args, r.args_raw),
        phase: r.phase || (open ? "run" : "done"),
        detail: r.detail,
        out: typeof r.result === "string" ? r.result : "",
        exit: typeof r.exit === "number" ? r.exit : null,
        truncated: !!r.truncated,
        done: !open,
      };
      const idx = steps.findIndex((s) => s.kind === "tool" && s.id === id);
      if (idx >= 0) steps[idx] = step;
      else steps.push(step);
    }
  }
  return {
    messageId,
    steps,
    hadTools,
    startedAt,
    finishedAt,
  };
}

function recordsForLive(
  live: LiveTurn,
  binding: Binding | null,
): TrajectoryRecord[] {
  void binding;
  return live.records;
}

function deriveForMessage(messageId: string): TurnTimeline | undefined {
  const st = getTraceState();
  const binding = bindings.get(messageId);
  const isActive = messageId === activeMessageId;

  /* 1. Streaming/just-finished run bound to this message. */
  const live = st.live;
  if (live) {
    const matches =
      (isActive && (binding?.runId == null || binding.runId === live.runId)) ||
      (binding?.runId != null && binding.runId === live.runId);
    if (matches) {
      const records = recordsForLive(live, binding ?? null);
      const startedAt =
        live.startedAt ||
        binding?.startedAt ||
        records.find((r) => typeof r.started_at === "number")?.started_at ||
        Date.now();
      const finishedAt = live.done
        ? live.endedAt ?? live.startedAt
        : binding?.finished && binding.endedAt
          ? binding.endedAt
          : null;
      return buildTimeline(messageId, records, startedAt, finishedAt);
    }
  }

  /* 2. Persisted projection keyed by message index (`a-i` / `u-i`). */
  const m = /^[au]-(\d+)$/.exec(messageId || "");
  if (m) {
    const idx = Number(m[1]);
    const turns = displayTurns(st);
    let anchor: TrajectoryRecord | undefined;
    let turn: TrajectoryTurn | undefined;
    for (const t of turns) {
      const rec = t.records.find(
        (r) => r.id === `msg:${idx}` || r.id === `msg:${idx}:reasoning`,
      );
      if (rec) {
        anchor = rec;
        turn = t;
        break;
      }
    }
    if (anchor && turn) {
      /* One process chain covers the whole turn: OpenUI only mounts the last
       * assistant segment of a run, while earlier steps hold the thinking and
       * tool records. */
      const records = turn.records;
      const startedAt =
        turn.started_at ??
        turn.records.find((r) => typeof r.started_at === "number")
          ?.started_at ??
        turn.records.find((r) => typeof r.ts === "number")?.ts ??
        Date.now();
      const lastTs = [...turn.records]
        .reverse()
        .map((r) => r.ended_at ?? r.ts)
        .find((v): v is number => typeof v === "number");
      const finishedAt =
        turn.ended_at ?? lastTs ?? startedAt + (turn.duration_ms ?? 0);
      return buildTimeline(messageId, records, startedAt, finishedAt);
    }
  }

  /* 3. A live turn that has already been replaced by its persisted turn. */
  if (binding) {
    const turns = displayTurns(st);
    const turn =
      (binding.turn != null
        ? turns.find((t) => t.turn === binding.turn)
        : undefined) ??
      (binding.runId != null && live && live.runId === binding.runId
        ? turns.find((t) => t.turn === live.turn)
        : undefined);
    if (turn) {
      const records = turn.records.filter(
        (r) => r.kind === "reasoning" || r.kind === "tool",
      );
      const startedAt =
        turn.started_at ?? binding.startedAt ?? Date.now();
      const finishedAt =
        turn.ended_at ??
        binding.endedAt ??
        (binding.finished ? (turn.started_at ?? binding.startedAt) : null);
      return buildTimeline(messageId, records, startedAt, finishedAt);
    }
  }

  return derivedCache.get(messageId);
}

export function getTurn(messageId: string): TurnTimeline | undefined {
  ensureTraceBridge();
  return derivedCache.get(messageId) ?? deriveForMessage(messageId);
}

export function getLatestTurn(): TurnTimeline | undefined {
  ensureTraceBridge();
  return activeMessageId ? deriveForMessage(activeMessageId) : undefined;
}

export function subscribeTimeline(listener: Listener): () => void {
  ensureTraceBridge();
  listeners.add(listener);
  return () => {
    listeners.delete(listener);
  };
}

export function turnDurationSec(turn: TurnTimeline, now = Date.now()): number {
  const end = turn.finishedAt ?? now;
  return Math.max(0, (end - turn.startedAt) / 1000);
}

export function formatDuration(sec: number): string {
  if (sec < 10) return `${sec.toFixed(1)}秒`;
  return `${Math.round(sec)}秒`;
}

/** Locale-style done labels (ui-chat `message.stepProcess.done.*`). */
const DONE_LABEL: Record<string, string> = {
  think: "已完成分析",
  shell: "执行了命令",
  edit: "修改了文件",
  write: "已写入文件",
  read: "已读取文件",
  search: "已搜索代码",
  tools: "已调用工具",
};

const LIVE_LABEL: Record<string, string> = {
  think: "正在分析请求",
  shell: "正在运行命令",
  edit: "正在编辑文件",
  write: "正在写入文件",
  read: "正在读取文件",
  search: "正在搜索代码",
  tools: "正在调用工具",
};

function toolKind(name: string): keyof typeof DONE_LABEL {
  const n = name.toLowerCase();
  if (/^(run_shell|bash|shell|run_command|exec|terminal)$/.test(n))
    return "shell";
  if (/^(write|write_file|create_file)$/.test(n)) return "write";
  if (/^(edit|edit_file|apply_patch|str_replace|search_replace)$/.test(n))
    return "edit";
  if (/^(read|read_file|cat|open)$/.test(n)) return "read";
  if (/^(grep|search|find|glob|codebase_search)$/.test(n)) return "search";
  return "tools";
}

/**
 * Collapsed-chain secondary title — mirrors ui-chat `processTitle` /
 * `thinkingTitle` (top kinds, join with 「并」/「，」).
 */
export function chainSummary(turn: TurnTimeline, live = false): string {
  const kinds: string[] = [];
  const seen = new Set<string>();
  for (const s of turn.steps) {
    const k = s.kind === "think" ? "think" : toolKind(s.name);
    if (seen.has(k)) continue;
    seen.add(k);
    kinds.push(k);
    if (kinds.length >= 3) break;
  }
  if (!kinds.length) return live ? "正在处理" : "过程";
  const table = live ? LIVE_LABEL : DONE_LABEL;
  const labels = kinds.map((k) => table[k] || table.tools);
  if (labels.length === 1) return labels[0];
  if (labels.length === 2) {
    const a = labels[0];
    const b = labels[1];
    const prefix = "已";
    if (!live && a.startsWith(prefix) && b.startsWith(prefix)) {
      return `${a}并${b.slice(prefix.length)}`;
    }
    return `${a}并${b.charAt(0).toLowerCase()}${b.slice(1)}`;
  }
  const joined = [
    labels[0],
    ...labels.slice(1).map((l) => l.charAt(0).toLowerCase() + l.slice(1)),
  ].join("，");
  return joined;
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
