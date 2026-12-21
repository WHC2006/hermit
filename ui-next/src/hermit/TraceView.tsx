/** Read-only trajectory view: three-lane time overview, virtualized record
 * table by turn, and an inspector. All data comes from trace.ts (persistent
 * /api/trajectory projection + live SSE events). */
import {
  useCallback,
  useEffect,
  useMemo,
  useRef,
  useState,
  type PointerEvent as ReactPointerEvent,
  type ReactNode,
} from "react";
import {
  displayRecords,
  displayTurns,
  getTraceState,
  jobIsActive,
  loadTrace,
  resetTrace,
  subscribeTrace,
  type TrajectoryJob,
  type TrajectoryRecord,
  type TrajectoryRequest,
  type TrajectoryTurn,
} from "./trace";
import { hermitApi, type HermitToolInfo, type HermitToolSchema } from "./api";
import { useStickyScroll } from "./useStickyScroll";

const KIND_LABEL: Record<string, string> = {
  user: "用户",
  context: "上下文",
  reasoning: "思考",
  assistant: "回复",
  tool: "工具",
  note: "笔记",
  compacted: "压缩",
  error: "错误",
};

const KIND_FILTERS = [
  "all",
  "user",
  "reasoning",
  "assistant",
  "tool",
  "context",
  "note",
  "compacted",
  "error",
];

const ROW_H = 68;
const ROW_H_COMPACT = 32;
const HEAD_H = 40;
const HEAD_H_COMPACT = 30;
const OVERSCAN = 6;

let toolsCache: HermitToolInfo[] | null = null;

function jobKey(j: TrajectoryJob): string {
  return `job:${j.id}`;
}

function jobStartMs(j: TrajectoryJob): number | null {
  return typeof j.started_at === "number" ? j.started_at : null;
}

function jobEndMs(j: TrajectoryJob): number | null {
  if (typeof j.ended_at === "number") return j.ended_at;
  const s = jobStartMs(j);
  if (j.status === "running" && s != null && typeof j.running_ms === "number")
    return s + j.running_ms;
  return null;
}

function jobDurationMs(j: TrajectoryJob): number | null {
  if (typeof j.duration_ms === "number") return j.duration_ms;
  if (typeof j.running_ms === "number") return j.running_ms;
  const s = jobStartMs(j);
  if (jobIsActive(j) && s != null) return Math.max(0, Date.now() - s);
  return null;
}

function jobKindLabel(kind?: string): string {
  if (!kind) return "后台任务";
  if (kind === "shell") return "Shell 任务";
  return kind;
}

function jobStatusLabel(j: TrajectoryJob): string {
  switch (j.status) {
    case "running":
    case "running_protected":
      return "运行中";
    case "queued":
      return "排队中";
    case "completed":
      return "完成";
    case "failed":
      return "失败";
    case "cancelled":
      return "已取消";
    case "interrupted":
      return "已中断";
    default:
      return j.status || "—";
  }
}

function kindLabel(kind?: string): string {
  return KIND_LABEL[kind || ""] || kind || "记录";
}

function fmtMs(v?: number | null): string {
  if (v == null || !Number.isFinite(v)) return "—";
  if (v < 1000) return `${Math.round(v)}ms`;
  if (v < 60000) return `${(v / 1000).toFixed(2)}s`;
  const m = Math.floor(v / 60000);
  const s = Math.round((v % 60000) / 1000);
  return `${m}m${s}s`;
}

function fmtClock(ts?: number | null): string {
  if (ts == null || !Number.isFinite(ts)) return "—";
  const d = new Date(ts);
  const p = (n: number, w = 2) => String(n).padStart(w, "0");
  return `${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}.${p(
    d.getMilliseconds(),
    3,
  )}`;
}

function recStart(r: TrajectoryRecord): number | null {
  if (typeof r.started_at === "number") return r.started_at;
  if (typeof r.ts === "number") return r.ts;
  return null;
}

function recEnd(r: TrajectoryRecord): number | null {
  if (typeof r.ended_at === "number") return r.ended_at;
  if (typeof r.ts === "number" && typeof r.duration_ms === "number")
    return r.ts + r.duration_ms;
  return recStart(r);
}

function recTitle(r: TrajectoryRecord): string {
  if (r.kind === "tool") return r.name || "tool";
  if (r.kind === "user") return r.text || "(空消息)";
  if (r.kind === "error") return r.text || "error";
  if (r.kind === "reasoning") return r.text || "";
  if (r.kind === "assistant") return r.text || "";
  return r.text || r.note_kind || r.id;
}

function recPreview(r: TrajectoryRecord): string {
  if (r.kind === "tool") {
    if (r.args_raw) return r.args_raw.replace(/\s+/g, " ").slice(0, 140);
    if (r.args) return JSON.stringify(r.args).slice(0, 140);
    return r.call_id || "";
  }
  const text = r.kind === "tool" ? r.result || "" : r.text || "";
  return text.replace(/\s+/g, " ").slice(0, 140);
}

function statusLabel(r: TrajectoryRecord): string {
  const s = r.status || (r.running ? "running" : "");
  if (r.kind === "tool" && typeof r.exit === "number") {
    return s === "running" || s === "live" ? "运行中" : `exit ${r.exit}`;
  }
  if (s === "live" || s === "running" || r.running) return "运行中";
  if (s === "error" || r.error) return "错误";
  if (s === "pending") return "等待";
  return "完成";
}

function isRunning(r: TrajectoryRecord): boolean {
  return !!r.running || r.status === "live" || r.status === "running";
}

/* --- three-lane time overview ------------------------------------------- */

type Bar = {
  id: string;
  rec?: TrajectoryRecord;
  job?: TrajectoryJob;
  lane: number;
  x: number;
  w: number;
  t0: number | null;
  t1: number | null;
};

function laneOf(kind?: string): number {
  if (kind === "reasoning" || kind === "assistant" || kind === "error")
    return 1;
  if (kind === "tool") return 2;
  return 0;
}

function Overview({
  records,
  jobs,
  selectedId,
  focusIds,
  onSelect,
  onFocus,
  liveTick,
}: {
  records: TrajectoryRecord[];
  jobs: TrajectoryJob[];
  selectedId: string | null;
  focusIds: Set<string> | null;
  onSelect: (id: string) => void;
  onFocus: (ids: Set<string> | null) => void;
  liveTick: number;
}): ReactNode {
  const [mode, setMode] = useState<"sequence" | "real">("sequence");
  const [hover, setHover] = useState<{
    bar: Bar;
    x: number;
    y: number;
  } | null>(null);
  const [drag, setDrag] = useState<{
    x0: number;
    x1: number;
    id: number;
  } | null>(null);
  const scrollRef = useRef<HTMLDivElement | null>(null);
  const pinnedRef = useRef(true);
  const progRef = useRef(false);
  const [paused, setPaused] = useState(false);

  const hasTiming = useMemo(
    () =>
      records.some(
        (r) =>
          typeof r.started_at === "number" ||
          typeof r.ts === "number" ||
          typeof r.duration_ms === "number",
      ) ||
      jobs.some(
        (j) =>
          typeof j.started_at === "number" ||
          typeof j.running_ms === "number" ||
          typeof j.duration_ms === "number",
      ),
    [records, jobs],
  );
  const effectiveMode = mode === "real" && hasTiming ? "real" : "sequence";

  const bars = useMemo<Bar[]>(() => {
    const out: Bar[] = [];
    if (effectiveMode === "sequence") {
      const barW = 10;
      const gap = 4;
      records.forEach((r, i) => {
        out.push({
          id: r.id,
          rec: r,
          lane: laneOf(r.kind),
          x: 8 + i * (barW + gap),
          w: barW,
          t0: recStart(r),
          t1: recEnd(r),
        });
      });
      /* Background jobs have no sequence slot among messages; show them as a
       * trailing block on the tool lane (real mode draws true spans). */
      jobs.forEach((j, k) => {
        out.push({
          id: jobKey(j),
          job: j,
          lane: 2,
          x: 8 + (records.length + k) * (barW + gap),
          w: barW,
          t0: jobStartMs(j),
          t1: jobEndMs(j),
        });
      });
      return out;
    }
    const starts = [
      ...records.map(recStart),
      ...jobs.map(jobStartMs),
    ].filter((v): v is number => typeof v === "number");
    const ends = [
      ...records.map(recEnd),
      ...jobs.map(jobEndMs),
    ].filter((v): v is number => typeof v === "number");
    if (!starts.length) return out;
    const min = Math.min(...starts);
    const max = Math.max(...ends, min + 1);
    const span = Math.max(1, max - min);
    const innerW = Math.max(600, records.length * 8);
    records.forEach((r) => {
      const t0 = recStart(r);
      const t1 = Math.max(t0 ?? min, recEnd(r) ?? t0 ?? min);
      if (t0 == null) return;
      const x = ((t0 - min) / span) * (innerW - 16) + 8;
      const w = Math.max(3, ((t1 - t0) / span) * (innerW - 16));
      out.push({
        id: r.id,
        rec: r,
        lane: laneOf(r.kind),
        x,
        w: Math.min(w, innerW - x),
        t0,
        t1,
      });
    });
    jobs.forEach((j) => {
      const t0 = jobStartMs(j);
      if (t0 == null) return;
      const now = Date.now();
      const t1 = Math.max(t0, jobEndMs(j) ?? (jobIsActive(j) ? now : t0));
      const x = ((t0 - min) / span) * (innerW - 16) + 8;
      const w = Math.max(3, ((t1 - t0) / span) * (innerW - 16));
      out.push({
        id: jobKey(j),
        job: j,
        lane: 2,
        x,
        w: Math.min(w, innerW - x),
        t0,
        t1,
      });
    });
    return out;
  }, [records, jobs, effectiveMode]);

  const innerW = useMemo(() => {
    if (!bars.length) return 480;
    if (effectiveMode === "sequence")
      return Math.max(480, (records.length + jobs.length) * 14 + 16);
    const maxX = Math.max(...bars.map((b) => b.x + b.w));
    return Math.max(600, maxX + 16);
  }, [bars, effectiveMode, records.length, jobs.length]);

  /* Follow the tail while pinned; wheel left/up pauses. */
  useEffect(() => {
    if (!pinnedRef.current) return;
    const el = scrollRef.current;
    if (!el) return;
    progRef.current = true;
    el.scrollLeft = el.scrollWidth;
    requestAnimationFrame(() => {
      progRef.current = false;
    });
  }, [bars.length, liveTick, effectiveMode]);

  const onScroll = () => {
    const el = scrollRef.current;
    if (!el || progRef.current) return;
    const dist = el.scrollWidth - el.scrollLeft - el.clientWidth;
    if (dist > 24 && pinnedRef.current) {
      pinnedRef.current = false;
      setPaused(true);
    } else if (dist <= 24 && !pinnedRef.current) {
      pinnedRef.current = true;
      setPaused(false);
    }
  };

  const localX = (e: { clientX: number }): number => {
    const inner = scrollRef.current?.firstElementChild as HTMLElement | null;
    if (!inner) return 0;
    const rect = inner.getBoundingClientRect();
    return e.clientX - rect.left;
  };

  const barAt = (x: number): Bar | undefined => {
    let best: Bar | undefined;
    let bestD = Infinity;
    for (const b of bars) {
      const d =
        x >= b.x && x <= b.x + b.w
          ? 0
          : Math.min(Math.abs(x - b.x), Math.abs(x - (b.x + b.w)));
      if (d < bestD) {
        bestD = d;
        best = b;
      }
    }
    return bestD <= 16 ? best : undefined;
  };

  const showHover = (b: Bar | undefined, e: ReactPointerEvent) => {
    if (!b) {
      setHover(null);
      return;
    }
    const wrap = scrollRef.current?.parentElement;
    if (!wrap) return;
    const rect = wrap.getBoundingClientRect();
    setHover({
      bar: b,
      x: Math.min(rect.width - 260, Math.max(8, e.clientX - rect.left + 12)),
      y: Math.max(4, e.clientY - rect.top - 54),
    });
  };

  const onPointerDown = (e: ReactPointerEvent<HTMLDivElement>) => {
    if (e.button !== 0) return;
    const x = localX(e);
    e.currentTarget.setPointerCapture?.(e.pointerId);
    setDrag({ x0: x, x1: x, id: e.pointerId });
    showHover(barAt(x), e);
  };
  const onPointerMove = (e: ReactPointerEvent<HTMLDivElement>) => {
    const x = localX(e);
    if (drag && drag.id === e.pointerId) {
      setDrag({ ...drag, x1: x });
      return;
    }
    showHover(barAt(x), e);
  };
  const onPointerUp = (e: ReactPointerEvent<HTMLDivElement>) => {
    if (!drag || drag.id !== e.pointerId) return;
    const x = localX(e);
    const moved = Math.abs(x - drag.x0);
    setDrag(null);
    if (moved > 4) {
      const lo = Math.min(drag.x0, x);
      const hi = Math.max(drag.x0, x);
      const hit = bars
        .filter((b) => b.x + b.w >= lo && b.x <= hi)
        .map((b) => b.id);
      onFocus(hit.length ? new Set(hit) : null);
      return;
    }
    const b = barAt(x);
    if (b) onSelect(b.id);
  };

  return (
    <div className="trace-overview">
      <div className="trace-overview__head">
        <div className="trace-overview__title">
          <span>时间概览</span>
          <span className="trace-overview__lanes">
            <i>输入/上下文</i>
            <i>助手/思考</i>
            <i>工具</i>
          </span>
        </div>
        <div className="trace-overview__modes" role="group" aria-label="时间模式">
          <button
            type="button"
            className={effectiveMode === "sequence" ? "is-on" : ""}
            onClick={() => setMode("sequence")}
          >
            序列
          </button>
          <button
            type="button"
            className={effectiveMode === "real" ? "is-on" : ""}
            disabled={!hasTiming}
            title={hasTiming ? "按真实起止时间缩放" : "暂无计时数据"}
            onClick={() => setMode("real")}
          >
            真实耗时
          </button>
          {paused ? (
            <button
              type="button"
              className="trace-overview__follow"
              onClick={() => {
                pinnedRef.current = true;
                setPaused(false);
                const el = scrollRef.current;
                if (el) el.scrollLeft = el.scrollWidth;
              }}
            >
              跟随最新
            </button>
          ) : null}
        </div>
      </div>
      <div className="trace-overview__wrap">
        <div
          ref={scrollRef}
          className="trace-overview__scroll"
          onScroll={onScroll}
          onWheel={(e) => {
            if (e.deltaX < 0 || (e.shiftKey && e.deltaY < 0)) {
              pinnedRef.current = false;
              setPaused(true);
            }
          }}
        >
          <div
            className="trace-overview__inner"
            style={{ width: `${innerW}px` }}
            onPointerDown={onPointerDown}
            onPointerMove={onPointerMove}
            onPointerUp={onPointerUp}
            onPointerLeave={() => {
              setHover(null);
            }}
          >
            {[0, 1, 2].map((lane) => (
              <div key={lane} className={`trace-overview__lane lane-${lane}`} />
            ))}
            {bars.map((b) => (
              <button
                key={b.id}
                type="button"
                className={`trace-overview__bar lane-${b.lane}${
                  b.job ? " is-job" : ""
                }${b.id === selectedId ? " is-selected" : ""}${
                  (b.job ? jobIsActive(b.job) : isRunning(b.rec!))
                    ? " is-live"
                    : ""
                }${focusIds && !focusIds.has(b.id) ? " is-dim" : ""}`}
                style={{
                  left: `${b.x}px`,
                  width: `${Math.max(4, b.w)}px`,
                  top: `${6 + b.lane * 20}px`,
                }}
                aria-label={
                  b.job
                    ? `后台任务 ${jobKindLabel(b.job.kind)} ${b.job.id}`
                    : `${kindLabel(b.rec?.kind)} ${recTitle(b.rec!)}`
                }
                tabIndex={-1}
              />
            ))}
            {drag && Math.abs(drag.x1 - drag.x0) > 4 ? (
              <div
                className="trace-overview__selection"
                style={{
                  left: `${Math.min(drag.x0, drag.x1)}px`,
                  width: `${Math.abs(drag.x1 - drag.x0)}px`,
                }}
              />
            ) : null}
          </div>
        </div>
        {hover ? (
          <div
            className="trace-overview__tip"
            style={{ left: `${hover.x}px`, top: `${hover.y}px` }}
          >
            {hover.bar.job ? (
              <>
                <strong>后台任务</strong>
                <span className="trace-overview__tip-title">
                  {jobKindLabel(hover.bar.job.kind)} · {hover.bar.job.id}
                </span>
                <span>状态 {jobStatusLabel(hover.bar.job)}</span>
                <span>
                  {fmtClock(hover.bar.job.started_at)} →{" "}
                  {jobIsActive(hover.bar.job)
                    ? "运行中"
                    : fmtClock(hover.bar.job.ended_at)}
                </span>
                <span>跨度 {fmtMs(jobDurationMs(hover.bar.job))}</span>
                {hover.bar.job.resource ? (
                  <span className="trace-overview__tip-title">
                    {hover.bar.job.resource}
                  </span>
                ) : null}
              </>
            ) : hover.bar.rec ? (
              <>
                <strong>{kindLabel(hover.bar.rec.kind)}</strong>
                <span className="trace-overview__tip-title">
                  {recTitle(hover.bar.rec).slice(0, 90) || hover.bar.rec.id}
                </span>
                <span>
                  {fmtClock(recStart(hover.bar.rec))} →{" "}
                  {fmtClock(recEnd(hover.bar.rec))}
                </span>
                <span>
                  耗时 {fmtMs(hover.bar.rec.duration_ms)}
                  {hover.bar.rec.ttft_ms != null
                    ? ` · TTFT ${fmtMs(hover.bar.rec.ttft_ms)}`
                    : ""}
                </span>
                {hover.bar.rec.duration_ms != null &&
                hover.bar.rec.ttft_ms != null ? (
                  <span>
                    解码{" "}
                    {fmtMs(
                      Math.max(
                        0,
                        hover.bar.rec.duration_ms - hover.bar.rec.ttft_ms,
                      ),
                    )}
                  </span>
                ) : null}
              </>
            ) : null}
          </div>
        ) : null}
      </div>
    </div>
  );
}

/* --- inspector ----------------------------------------------------------- */

const INSPECT_TABS = [
  ["overview", "概览"],
  ["input", "输入"],
  ["output", "输出"],
  ["thinking", "思考"],
  ["schema", "Schema"],
  ["raw", "原始 JSON"],
] as const;

type InspectTab = (typeof INSPECT_TABS)[number][0];

function CopyBtn({ text, label }: { text: string; label: string }) {
  const [done, setDone] = useState(false);
  return (
    <button
      type="button"
      className="trace-copy"
      onClick={() => {
        void navigator.clipboard?.writeText(text).then(() => {
          setDone(true);
          setTimeout(() => setDone(false), 1200);
        });
      }}
    >
      {done ? "已复制" : label}
    </button>
  );
}

function MetaRow({ k, v }: { k: string; v: ReactNode }) {
  return (
    <div className="trace-meta__row">
      <span>{k}</span>
      <div>{v}</div>
    </div>
  );
}

function SchemaParams({ schema }: { schema?: HermitToolSchema }) {
  const props =
    schema && schema.properties && typeof schema.properties === "object"
      ? schema.properties
      : {};
  const required = new Set(
    schema && Array.isArray(schema.required) ? schema.required : [],
  );
  const entries = Object.entries(props);
  if (!entries.length)
    return <p className="trace-inspector__hint">该工具不接受参数。</p>;
  return (
    <div className="trace-schema__params">
      {entries.map(([name, p]) => {
        const enumVals = p && (p as { enum?: unknown }).enum;
        return (
          <div key={name} className="trace-schema__param">
            <div className="trace-schema__param-head">
              <code>{name}</code>
              <span className="trace-schema__type">{p?.type || "any"}</span>
              {required.has(name) ? (
                <span className="trace-schema__req">必填</span>
              ) : null}
            </div>
            {p?.description ? (
              <div className="trace-schema__pdesc">{p.description}</div>
            ) : null}
            {enumVals !== undefined ? (
              <div className="trace-schema__pdesc">
                可选值：
                {Array.isArray(enumVals)
                  ? enumVals.map((v) => String(v)).join(" | ")
                  : String(enumVals)}
              </div>
            ) : null}
          </div>
        );
      })}
    </div>
  );
}

function Inspector({
  rec,
  job,
  request,
  tools,
  toolsLoading,
  onClose,
}: {
  rec: TrajectoryRecord | null;
  job: TrajectoryJob | null;
  request?: TrajectoryRequest;
  tools: HermitToolInfo[];
  toolsLoading?: boolean;
  onClose: () => void;
}): ReactNode {
  const [tab, setTab] = useState<InspectTab>("overview");
  useEffect(() => {
    setTab("overview");
  }, [rec?.id, job?.id]);

  const raw = useMemo(
    () => (job ? JSON.stringify(job, null, 2) : rec ? JSON.stringify(rec, null, 2) : ""),
    [rec, job],
  );
  const argsText = useMemo(() => {
    if (!rec) return "";
    if (rec.args_raw) return rec.args_raw;
    if (rec.args && typeof rec.args === "object")
      return JSON.stringify(rec.args, null, 2);
    return "";
  }, [rec]);
  const resultText = typeof rec?.result === "string" ? rec.result : "";
  const thinkingText =
    rec?.kind === "reasoning" || rec?.kind === "assistant"
      ? rec.text || ""
      : "";
  const tool =
    rec?.kind === "tool" && rec.name
      ? tools.find((t) => t.name === rec.name)
      : undefined;
  const visibleTabs = INSPECT_TABS.filter(
    ([id]) => id !== "schema" || rec?.kind === "tool",
  );
  const open = !!rec || !!job;

  return (
    <aside
      className={`trace-inspector${open ? " is-open" : ""}`}
      aria-label="轨迹检查器"
    >
      <div className="trace-inspector__head">
        <strong>
          {job ? "后台任务" : rec ? kindLabel(rec.kind) : "检查器"}
        </strong>
        {open ? (
          <button
            type="button"
            className="trace-inspector__close"
            aria-label="关闭检查器"
            onClick={onClose}
          >
            ×
          </button>
        ) : null}
      </div>
      {!open ? (
        <div className="trace-inspector__empty">
          <p>选择一条记录查看输入、输出、思考、Schema 与原始 JSON。</p>
          <p className="trace-inspector__hint">
            悬停时间概览可看起止时刻、耗时与 TTFT；拖选可聚焦一段记录。后台任务的跨度会叠加在工具泳道上。
          </p>
        </div>
      ) : job ? (
        <div className="trace-inspector__body">
          <div className="trace-meta">
            <MetaRow k="任务 ID" v={<code>{job.id}</code>} />
            <MetaRow k="类型" v={jobKindLabel(job.kind)} />
            <MetaRow
              k="状态"
              v={
                <span
                  className={
                    job.status === "failed"
                      ? "trace-bad"
                      : jobIsActive(job)
                        ? "trace-row__status is-live"
                        : ""
                  }
                >
                  {jobStatusLabel(job)}
                </span>
              }
            />
            {job.resource ? (
              <MetaRow k="资源" v={<code>{job.resource}</code>} />
            ) : null}
            {typeof job.exit_code === "number" ? (
              <MetaRow k="退出码" v={job.exit_code} />
            ) : null}
            <MetaRow k="开始" v={fmtClock(job.started_at)} />
            <MetaRow
              k="结束"
              v={jobIsActive(job) ? "运行中…" : fmtClock(job.ended_at)}
            />
            <MetaRow k="跨度" v={fmtMs(jobDurationMs(job))} />
          </div>
          <div className="trace-inspector__bar trace-inspector__bar--gap">
            <CopyBtn text={raw} label="复制 JSON" />
          </div>
          <pre className="trace-pre">{raw}</pre>
        </div>
      ) : rec ? (
        <>
          <div className="trace-inspector__tabs" role="tablist">
            {visibleTabs.map(([id, label]) => (
              <button
                key={id}
                type="button"
                role="tab"
                aria-selected={tab === id}
                className={tab === id ? "is-on" : ""}
                onClick={() => setTab(id)}
              >
                {label}
              </button>
            ))}
          </div>
          <div className="trace-inspector__body">
            {tab === "overview" ? (
              <div className="trace-meta">
                <MetaRow k="记录 ID" v={<code>{rec.id}</code>} />
                <MetaRow k="类型" v={kindLabel(rec.kind)} />
                <MetaRow
                  k="位置"
                  v={`轮次 ${rec.turn ?? "—"} · 步骤 ${rec.step ?? "—"}`}
                />
                <MetaRow k="状态" v={statusLabel(rec)} />
                {rec.kind === "tool" ? (
                  <>
                    <MetaRow
                      k="工具"
                      v={
                        <>
                          <code>{rec.name || "tool"}</code>
                          <button
                            type="button"
                            className="trace-link"
                            onClick={() => {
                              setTab("schema");
                            }}
                          >
                            Schema
                          </button>
                        </>
                      }
                    />
                    <MetaRow k="call_id" v={<code>{rec.call_id || "—"}</code>} />
                    {typeof rec.exit === "number" ? (
                      <MetaRow k="退出码" v={rec.exit} />
                    ) : null}
                    {rec.truncated ? (
                      <MetaRow k="截断" v="输出已截断" />
                    ) : null}
                  </>
                ) : null}
                <MetaRow k="开始" v={fmtClock(rec.started_at ?? rec.ts)} />
                <MetaRow
                  k="结束"
                  v={fmtClock(rec.ended_at ?? (rec.ts ?? null))}
                />
                <MetaRow k="耗时" v={fmtMs(rec.duration_ms)} />
                <MetaRow k="TTFT" v={fmtMs(rec.ttft_ms)} />
                {rec.duration_ms != null && rec.ttft_ms != null ? (
                  <MetaRow
                    k="解码耗时"
                    v={fmtMs(Math.max(0, rec.duration_ms - rec.ttft_ms))}
                  />
                ) : null}
                {rec.model ? <MetaRow k="模型" v={rec.model} /> : null}
                {rec.usage ? (
                  <MetaRow
                    k="Token"
                    v={
                      <span className="trace-mono">
                        in {rec.usage.prompt ?? "—"} · out{" "}
                        {rec.usage.completion ?? "—"} · cache{" "}
                        {rec.usage.cached ?? "—"} · reasoning{" "}
                        {rec.usage.reasoning ?? "—"}
                        {rec.usage.cost != null
                          ? ` · cost ${rec.usage.cost}`
                          : ""}
                      </span>
                    }
                  />
                ) : null}
                {request ? (
                  <MetaRow
                    k="步骤请求"
                    v={
                      <span className="trace-mono">
                        {request.model || "—"} · {fmtMs(request.duration_ms)} ·
                        TTFT {fmtMs(request.ttft_ms)} ·{" "}
                        {request.finish_reason || (request.ok ? "ok" : "—")}
                      </span>
                    }
                  />
                ) : null}
                {rec.attachments && rec.attachments.length ? (
                  <MetaRow
                    k="附件"
                    v={
                      <ul className="trace-attachments">
                        {rec.attachments.map((a, i) => {
                          const ao = a as {
                            name?: string;
                            mime?: string;
                            bytes?: number;
                          };
                          return (
                            <li key={i}>
                              {ao.name || `附件 ${i + 1}`}
                              {ao.mime ? ` · ${ao.mime}` : ""}
                              {typeof ao.bytes === "number"
                                ? ` · ${ao.bytes} B`
                                : ""}
                            </li>
                          );
                        })}
                      </ul>
                    }
                  />
                ) : null}
                {rec.error ? <MetaRow k="错误" v="是" /> : null}
              </div>
            ) : null}
            {tab === "input" ? (
              argsText ? (
                <>
                  <div className="trace-inspector__bar">
                    <CopyBtn text={argsText} label="复制参数" />
                  </div>
                  <pre className="trace-pre">{argsText}</pre>
                </>
              ) : (
                <p className="trace-inspector__hint">这条记录没有输入参数。</p>
              )
            ) : null}
            {tab === "output" ? (
              resultText || rec.kind === "assistant" || rec.kind === "error" ? (
                <>
                  <div className="trace-inspector__bar">
                    <CopyBtn
                      text={resultText || rec.text || ""}
                      label="复制输出"
                    />
                    {typeof rec.exit === "number" ? (
                      <span className={rec.exit === 0 ? "trace-ok" : "trace-bad"}>
                        exit {rec.exit}
                      </span>
                    ) : null}
                  </div>
                  <pre className="trace-pre">
                    {resultText || rec.text || ""}
                    {rec.truncated ? "\n…(截断)" : ""}
                  </pre>
                </>
              ) : (
                <p className="trace-inspector__hint">这条记录没有输出。</p>
              )
            ) : null}
            {tab === "thinking" ? (
              thinkingText ? (
                <>
                  <div className="trace-inspector__bar">
                    <CopyBtn text={thinkingText} label="复制思考" />
                  </div>
                  <pre className="trace-pre">{thinkingText}</pre>
                </>
              ) : (
                <p className="trace-inspector__hint">这条记录没有思考内容。</p>
              )
            ) : null}
            {tab === "schema" ? (
              tool ? (
                <div className="trace-schema">
                  <div className="trace-inspector__bar">
                    <span className="trace-schema__title">
                      <code>{tool.name}</code>
                      <span
                        className={`trace-schema__perm perm-${tool.perm || "meta"}`}
                      >
                        {tool.perm || "tool"}
                      </span>
                      {tool.active === false ? (
                        <span className="trace-schema__off">当前未启用</span>
                      ) : null}
                    </span>
                    <CopyBtn
                      text={JSON.stringify(tool.parameters || {}, null, 2)}
                      label="复制 Schema"
                    />
                  </div>
                  <div className="trace-schema__meta">
                    {tool.owner ? <span>来源 {tool.owner}</span> : null}
                    {tool.available === false ? (
                      <span className="trace-bad">
                        不可用{tool.why ? `：${tool.why}` : ""}
                      </span>
                    ) : null}
                  </div>
                  {tool.desc ? (
                    <p className="trace-schema__desc">{tool.desc}</p>
                  ) : null}
                  <SchemaParams schema={tool.parameters} />
                  <details className="trace-schema__raw">
                    <summary>JSON Schema</summary>
                    <pre className="trace-pre">
                      {JSON.stringify(tool.parameters || {}, null, 2)}
                    </pre>
                  </details>
                </div>
              ) : (
                <p className="trace-inspector__hint">
                  {toolsLoading
                    ? "正在读取工具 Schema…"
                    : `当前配置中找不到工具「${rec.name || "tool"}」的 Schema（可能来自插件/MCP 或历史会话）。`}
                </p>
              )
            ) : null}
            {tab === "raw" ? (
              <>
                <div className="trace-inspector__bar">
                  <CopyBtn text={raw} label="复制 JSON" />
                </div>
                <pre className="trace-pre">{raw}</pre>
              </>
            ) : null}
          </div>
        </>
      ) : null}
    </aside>
  );
}

/* --- trace view ---------------------------------------------------------- */

type Entry =
  | { type: "turn"; key: string; turn: TrajectoryTurn; count: number }
  | { type: "jobs-head"; key: string; count: number; running: number }
  | { type: "job"; key: string; job: TrajectoryJob }
  | {
      type: "record";
      key: string;
      rec: TrajectoryRecord;
      turn: number;
    };

export function TraceView({
  sessionId,
  onBackToChat,
}: {
  sessionId: string | null;
  onBackToChat?: () => void;
}): ReactNode {
  const [, bump] = useState(0);
  const [kind, setKind] = useState("all");
  const [query, setQuery] = useState("");
  const [collapsed, setCollapsed] = useState<Set<number>>(new Set());
  const [focusIds, setFocusIds] = useState<Set<string> | null>(null);
  const [selectedId, setSelectedId] = useState<string | null>(null);
  const [pageLimit, setPageLimit] = useState(200);
  const [pendingReveal, setPendingReveal] = useState<string | null>(null);
  const [scrollTop, setScrollTop] = useState(0);
  const [viewH, setViewH] = useState(640);
  const [compact, setCompact] = useState(() => {
    try {
      return localStorage.getItem("hermit.trace.compact") === "1";
    } catch {
      return false;
    }
  });
  const [jobsCollapsed, setJobsCollapsed] = useState(false);
  const [tools, setTools] = useState<HermitToolInfo[]>(toolsCache || []);
  const [toolsLoading, setToolsLoading] = useState(!toolsCache);
  const scrollRef = useRef<HTMLDivElement | null>(null);
  const [scrollEl, setScrollEl] = useState<HTMLDivElement | null>(null);

  useEffect(() => subscribeTrace(() => bump((n) => n + 1)), []);

  useEffect(() => {
    try {
      localStorage.setItem("hermit.trace.compact", compact ? "1" : "0");
    } catch {
      /* private mode: keep the in-memory preference */
    }
  }, [compact]);

  /* Tool schemas are global for this config; fetch once and cache. */
  useEffect(() => {
    if (toolsCache) {
      setTools(toolsCache);
      setToolsLoading(false);
      return;
    }
    let alive = true;
    setToolsLoading(true);
    hermitApi
      .tools()
      .then((res) => {
        toolsCache = res.tools || [];
        if (alive) {
          setTools(toolsCache);
          setToolsLoading(false);
        }
      })
      .catch(() => {
        if (alive) setToolsLoading(false);
      });
    return () => {
      alive = false;
    };
  }, []);

  /* Initial load + session changes (App may also load; token guard dedupes). */
  useEffect(() => {
    const st = getTraceState();
    if (sessionId && st.session !== sessionId && !st.loading) {
      resetTrace(sessionId);
      void loadTrace(sessionId);
    } else if (!st.loaded && !st.loading) {
      void loadTrace(sessionId || undefined);
    }
  }, [sessionId]);

  const setScrollNode = useCallback((node: HTMLDivElement | null) => {
    scrollRef.current = node;
    setScrollEl(node);
  }, []);

  const { showJump, jumpToBottom, pinned } = useStickyScroll(undefined, scrollEl);

  useEffect(() => {
    if (!scrollEl) return;
    const ro = new ResizeObserver(() => setViewH(scrollEl.clientHeight || 640));
    ro.observe(scrollEl);
    setViewH(scrollEl.clientHeight || 640);
    return () => ro.disconnect();
  }, [scrollEl]);

  const st = getTraceState();
  const turns = displayTurns(st);
  const allRecords = displayRecords(st);

  /* Per-turn records after filters + focus; last `pageLimit` win (paged
   * backwards with 「加载更早记录」). */
  const filteredByTurn = useMemo(() => {
    const q = query.trim().toLowerCase();
    const out: { turn: TrajectoryTurn; recs: TrajectoryRecord[] }[] = [];
    for (const t of turns) {
      const recs = t.records.filter((r) => {
        if (kind !== "all" && r.kind !== kind) return false;
        if (focusIds && !focusIds.has(r.id)) return false;
        if (!q) return true;
        const hay = [
          r.kind,
          r.id,
          r.name,
          r.call_id,
          r.text,
          r.args_raw,
          r.result,
          r.model,
        ]
          .filter((v) => typeof v === "string")
          .join("\n")
          .toLowerCase();
        return hay.includes(q);
      });
      if (recs.length || (kind === "all" && !q && !focusIds)) {
        out.push({ turn: t, recs });
      }
    }
    return out;
  }, [turns, kind, query, focusIds]);

  const totalFiltered = useMemo(
    () => filteredByTurn.reduce((n, t) => n + t.recs.length, 0),
    [filteredByTurn],
  );

  const filteredJobs = useMemo(() => {
    if (kind !== "all" && kind !== "tool") return [];
    const q = query.trim().toLowerCase();
    return st.jobs.filter((j) => {
      if (focusIds && !focusIds.has(jobKey(j))) return false;
      if (!q) return true;
      const hay = [j.id, j.kind, j.status, j.resource]
        .filter((v) => typeof v === "string")
        .join("\n")
        .toLowerCase();
      return hay.includes(q);
    });
  }, [st.jobs, kind, query, focusIds]);

  const entries = useMemo<Entry[]>(() => {
    const keepFrom = Math.max(0, totalFiltered - pageLimit);
    let seen = 0;
    const out: Entry[] = [];
    if (filteredJobs.length) {
      out.push({
        type: "jobs-head",
        key: "jobs-head",
        count: filteredJobs.length,
        running: filteredJobs.filter(jobIsActive).length,
      });
      if (!jobsCollapsed) {
        for (const j of filteredJobs) {
          out.push({ type: "job", key: `job-${j.id}`, job: j });
        }
      }
    }
    for (const { turn, recs } of filteredByTurn) {
      const isCollapsed = collapsed.has(turn.turn);
      const included: TrajectoryRecord[] = [];
      for (const r of recs) {
        if (seen >= keepFrom) included.push(r);
        seen++;
      }
      if (!included.length && !(recs.length === 0 && !isCollapsed)) continue;
      out.push({
        type: "turn",
        key: `turn-${turn.turn}`,
        turn,
        count: recs.length,
      });
      if (!isCollapsed) {
        for (const r of included) {
          out.push({
            type: "record",
            key: `rec-${turn.turn}-${r.id}`,
            rec: { ...r, turn: turn.turn },
            turn: turn.turn,
          });
        }
      }
    }
    return out;
  }, [
    filteredByTurn,
    filteredJobs,
    jobsCollapsed,
    collapsed,
    pageLimit,
    totalFiltered,
  ]);

  const rowH = compact ? ROW_H_COMPACT : ROW_H;
  const headH = compact ? HEAD_H_COMPACT : HEAD_H;

  const offsets = useMemo(() => {
    const arr: number[] = [];
    let y = 0;
    for (const e of entries) {
      arr.push(y);
      y += e.type === "turn" || e.type === "jobs-head" ? headH : rowH;
    }
    arr.push(y);
    return arr;
  }, [entries, rowH, headH]);

  const totalHeight = offsets[entries.length] || 0;

  const visibleRange = useMemo(() => {
    const from = Math.max(0, scrollTop - OVERSCAN * rowH);
    const to = scrollTop + viewH + OVERSCAN * rowH;
    let a = 0;
    let b = entries.length;
    while (a < b) {
      const m = (a + b) >> 1;
      if (offsets[m + 1] <= from) a = m + 1;
      else b = m;
    }
    const start = a;
    b = entries.length;
    while (a < b) {
      const m = (a + b) >> 1;
      if (offsets[m] < to) a = m + 1;
      else b = m;
    }
    return [start, Math.min(entries.length, a + 1)] as const;
  }, [entries.length, offsets, scrollTop, viewH, rowH]);

  /* Reveal a record selected from the overview / search. */
  useEffect(() => {
    if (!pendingReveal || !scrollEl) return;
    const idx = entries.findIndex(
      (e) =>
        (e.type === "record" && e.rec.id === pendingReveal) ||
        (e.type === "job" && jobKey(e.job) === pendingReveal),
    );
    if (idx >= 0) {
      const top = Math.max(0, offsets[idx] - 90);
      scrollEl.scrollTo({ top, behavior: "smooth" });
      setPendingReveal(null);
    }
  }, [pendingReveal, entries, offsets, scrollEl]);

  const selected = useMemo(() => {
    if (!selectedId) return null;
    for (const t of turns) {
      const r = t.records.find((x) => x.id === selectedId);
      if (r) return r;
    }
    return null;
  }, [selectedId, turns]);

  const selectedJob = useMemo(() => {
    if (!selectedId || !selectedId.startsWith("job:")) return null;
    return st.jobs.find((j) => jobKey(j) === selectedId) || null;
  }, [selectedId, st.jobs]);

  const selectedRequest = useMemo(() => {
    if (!selected) return undefined;
    return st.requests.find(
      (r) => r.turn === selected.turn && r.step === selected.step,
    );
  }, [selected, st.requests]);

  const revealRecord = useCallback((id: string) => {
    setKind("all");
    setQuery("");
    setFocusIds(null);
    setCollapsed(new Set());
    setJobsCollapsed(false);
    setPageLimit((n) => Math.max(n, 400));
    setSelectedId(id);
    setPendingReveal(id);
  }, []);

  const toggleTurn = (turn: number) => {
    setCollapsed((prev) => {
      const next = new Set(prev);
      if (next.has(turn)) next.delete(turn);
      else next.add(turn);
      return next;
    });
  };

  const reqDur = st.requests.reduce(
    (n, r) => n + (typeof r.duration_ms === "number" ? r.duration_ms : 0),
    0,
  );
  const tokens = st.requests.reduce(
    (n, r) =>
      n +
      (typeof r.usage?.prompt === "number" ? r.usage.prompt : 0) +
      (typeof r.usage?.completion === "number" ? r.usage.completion : 0),
    0,
  );
  const busy = st.busy || !!st.live;
  const [a, b] = visibleRange;

  return (
    <div className="trace-view">
      <div className="trace-view__top">
        <Overview
          records={allRecords}
          jobs={st.jobs}
          selectedId={selectedId}
          focusIds={focusIds}
          onSelect={revealRecord}
          onFocus={(ids) => setFocusIds(ids)}
          liveTick={st.seq + allRecords.length + st.generated_at}
        />
        <div className="trace-toolbar">
          <div className="trace-toolbar__kinds" role="group" aria-label="类型筛选">
            {KIND_FILTERS.map((k) => (
              <button
                key={k}
                type="button"
                className={kind === k ? "is-on" : ""}
                aria-pressed={kind === k}
                onClick={() => {
                  setKind(k);
                  scrollEl?.scrollTo({ top: 0 });
                }}
              >
                {k === "all" ? "全部" : kindLabel(k)}
              </button>
            ))}
          </div>
          <div className="trace-toolbar__right">
            <input
              type="search"
              className="trace-search"
              placeholder="搜索记录、工具、参数…"
              value={query}
              onChange={(e) => setQuery(e.target.value)}
            />
            <button
              type="button"
              className={`trace-tool${compact ? " is-on" : ""}`}
              title="紧凑单行：输出预览与标题同一行，适合浏览长任务轨迹"
              aria-pressed={compact}
              onClick={() => setCompact((v) => !v)}
            >
              {compact ? "舒适视图" : "紧凑单行"}
            </button>
            <button
              type="button"
              className="trace-tool"
              title="重新加载轨迹快照"
              onClick={() => void loadTrace(st.session || sessionId || undefined)}
            >
              {st.loading ? "刷新中…" : "刷新"}
            </button>
            {onBackToChat ? (
              <button
                type="button"
                className="trace-tool"
                onClick={onBackToChat}
              >
                回到对话
              </button>
            ) : null}
          </div>
        </div>
        <div className="trace-summary">
          <span className={`trace-dot${busy ? " is-live" : ""}`} />
          <span>{busy ? "实时运行中" : "空闲"}</span>
          <span>{st.session || sessionId || "当前会话"}</span>
          <span>{turns.length} 轮</span>
          <span>{allRecords.length} 条记录</span>
          {st.jobs.length ? <span>{st.jobs.length} 个后台任务</span> : null}
          <span>{st.requests.length} 次模型请求</span>
          {reqDur > 0 ? <span>请求耗时 {fmtMs(reqDur)}</span> : null}
          {tokens > 0 ? <span>Token {tokens}</span> : null}
          {focusIds ? (
            <button
              type="button"
              className="trace-focus-chip"
              onClick={() => setFocusIds(null)}
            >
              聚焦 {focusIds.size} 条 · 清除
            </button>
          ) : null}
          {st.error ? <span className="trace-bad">加载失败：{st.error}</span> : null}
        </div>
      </div>

      <div className="trace-view__body">
        <div className="trace-table-wrap">
          {totalFiltered > pageLimit ? (
            <div className="trace-load-more">
              <button
                type="button"
                className="trace-tool"
                onClick={() => setPageLimit((n) => n + 200)}
              >
                加载更早记录（已载入 {pageLimit} / {totalFiltered}）
              </button>
            </div>
          ) : null}
          <div
            className="trace-scroll"
            ref={setScrollNode}
            onScroll={(e) => setScrollTop(e.currentTarget.scrollTop)}
            tabIndex={0}
          >
            {!st.loaded && st.loading ? (
              <div className="trace-empty">正在加载轨迹…</div>
            ) : !entries.length ? (
              <div className="trace-empty">
                <p>
                  {st.loaded
                    ? query || kind !== "all" || focusIds
                      ? "没有匹配的记录，试试调整筛选。"
                      : "这个会话还没有轨迹记录。"
                    : "正在读取会话轨迹…"}
                </p>
                {onBackToChat ? (
                  <button
                    type="button"
                    className="trace-tool"
                    onClick={onBackToChat}
                  >
                    回到对话开始一轮
                  </button>
                ) : null}
              </div>
            ) : (
              <div
                className="trace-rows"
                style={{ height: `${Math.max(totalHeight, 1)}px` }}
              >
                {entries.slice(a, b).map((e, i) => {
                  const idx = a + i;
                  const top = offsets[idx];
                  if (e.type === "turn") {
                    const isCollapsed = collapsed.has(e.turn.turn);
                    return (
                      <div
                        key={e.key}
                        className="trace-turn-head"
                        style={{ top: `${top}px`, height: `${headH}px` }}
                      >
                        <button
                          type="button"
                          className="trace-turn-head__btn"
                          aria-expanded={!isCollapsed}
                          onClick={() => toggleTurn(e.turn.turn)}
                        >
                          <span className="trace-turn-head__chev">
                            {isCollapsed ? "▸" : "▾"}
                          </span>
                          <strong>轮次 {e.turn.turn}</strong>
                          <span className="trace-turn-head__meta">
                            {e.count} 条
                            {e.turn.duration_ms != null
                              ? ` · ${fmtMs(e.turn.duration_ms)}`
                              : ""}
                            {e.turn.ok === false ? " · 失败" : ""}
                          </span>
                        </button>
                      </div>
                    );
                  }
                  if (e.type === "jobs-head") {
                    return (
                      <div
                        key={e.key}
                        className="trace-turn-head trace-jobs-head"
                        style={{ top: `${top}px`, height: `${headH}px` }}
                      >
                        <button
                          type="button"
                          className="trace-turn-head__btn"
                          aria-expanded={!jobsCollapsed}
                          onClick={() => setJobsCollapsed((v) => !v)}
                        >
                          <span className="trace-turn-head__chev">
                            {jobsCollapsed ? "▸" : "▾"}
                          </span>
                          <strong>后台任务</strong>
                          <span className="trace-turn-head__meta">
                            {e.count} 项
                            {e.running ? ` · ${e.running} 运行中` : ""}
                          </span>
                        </button>
                      </div>
                    );
                  }
                  if (e.type === "job") {
                    const j = e.job;
                    const active = jobIsActive(j);
                    const failed =
                      j.status === "failed" || j.status === "cancelled";
                    return (
                      <button
                        key={e.key}
                        type="button"
                        className={`trace-row trace-job-row badge-job${
                          compact ? " is-compact" : ""
                        }${selectedId === jobKey(j) ? " is-selected" : ""}${
                          active ? " is-live" : ""
                        }${failed ? " is-fail" : ""}`}
                        style={{ top: `${top}px`, height: `${rowH}px` }}
                        onClick={() => setSelectedId(jobKey(j))}
                      >
                        <span className="trace-row__badge">
                          后台任务
                          {typeof j.exit_code === "number" && !active ? (
                            <i
                              className={j.exit_code === 0 ? "is-ok" : "is-bad"}
                            >
                              exit {j.exit_code}
                            </i>
                          ) : null}
                        </span>
                        <span className="trace-row__main">
                          <span className="trace-row__title">
                            {jobKindLabel(j.kind)}{" "}
                            <code className="trace-job-row__id">{j.id}</code>
                          </span>
                          {compact ? (
                            <span className="trace-row__inline">
                              {j.resource || "无资源锁"}
                              {jobStartMs(j) != null
                                ? ` · ${fmtClock(j.started_at)} → ${
                                    active ? "运行中" : fmtClock(j.ended_at)
                                  }`
                                : ""}
                            </span>
                          ) : (
                            <span className="trace-row__sub">
                              {j.resource || "无资源锁"} ·{" "}
                              {fmtClock(j.started_at)} →{" "}
                              {active ? "运行中" : fmtClock(j.ended_at)} · 跨度{" "}
                              {fmtMs(jobDurationMs(j))}
                            </span>
                          )}
                        </span>
                        <span className="trace-row__side">
                          <span
                            className={`trace-row__status${
                              active ? " is-live" : ""
                            }${failed ? " is-fail" : ""}`}
                          >
                            {jobStatusLabel(j)}
                          </span>
                          {!compact ? (
                            <span className="trace-row__time">
                              {fmtClock(j.started_at)} →{" "}
                              {active ? "…" : fmtClock(j.ended_at)}
                            </span>
                          ) : null}
                          <span className="trace-row__dur">
                            跨度 {fmtMs(jobDurationMs(j))}
                          </span>
                        </span>
                      </button>
                    );
                  }
                  const r = e.rec;
                  const live = isRunning(r);
                  return (
                    <button
                      key={e.key}
                      type="button"
                      className={`trace-row kind-${r.kind}${
                        compact ? " is-compact" : ""
                      }${
                        selectedId === r.id ? " is-selected" : ""
                      }${live ? " is-live" : ""}${
                        r.error || r.status === "error" ? " is-fail" : ""
                      }`}
                      style={{ top: `${top}px`, height: `${rowH}px` }}
                      onClick={() => setSelectedId(r.id)}
                    >
                      <span className={`trace-row__badge badge-${r.kind}`}>
                        {kindLabel(r.kind)}
                        {r.kind === "tool" && typeof r.exit === "number" ? (
                          <i className={r.exit === 0 ? "is-ok" : "is-bad"}>
                            exit {r.exit}
                          </i>
                        ) : null}
                      </span>
                      <span className="trace-row__main">
                        <span className="trace-row__title">
                          {r.step != null ? (
                            <em>步 {r.step}</em>
                          ) : null}
                          {recTitle(r).replace(/\s+/g, " ").slice(0, 160)}
                        </span>
                        {compact ? (
                          <span className="trace-row__inline">
                            {recPreview(r)}
                          </span>
                        ) : (
                          <span className="trace-row__sub">
                            {recPreview(r)}
                          </span>
                        )}
                      </span>
                      <span className="trace-row__side">
                        <span
                          className={`trace-row__status${
                            live ? " is-live" : ""
                          }${r.error || r.status === "error" ? " is-fail" : ""}`}
                        >
                          {statusLabel(r)}
                        </span>
                        {!compact ? (
                          <span className="trace-row__time">
                            {fmtClock(r.started_at ?? r.ts)}
                          </span>
                        ) : null}
                        {r.duration_ms != null ? (
                          <span className="trace-row__dur">
                            {fmtMs(r.duration_ms)}
                            {!compact && r.ttft_ms != null
                              ? ` · ttft ${fmtMs(r.ttft_ms)}`
                              : ""}
                          </span>
                        ) : null}
                      </span>
                    </button>
                  );
                })}
              </div>
            )}
          </div>
          {showJump ? (
            <button
              type="button"
              className={`trace-jump${pinned ? "" : " is-show"}`}
              onClick={jumpToBottom}
            >
              ↓ 回到底部
            </button>
          ) : (
            <button
              type="button"
              className="trace-jump"
              aria-hidden
              tabIndex={-1}
              onClick={jumpToBottom}
            >
              ↓ 回到底部
            </button>
          )}
        </div>
        <Inspector
          rec={selected}
          job={selectedJob}
          request={selectedRequest}
          tools={tools}
          toolsLoading={toolsLoading}
          onClose={() => setSelectedId(null)}
        />
      </div>
    </div>
  );
}
