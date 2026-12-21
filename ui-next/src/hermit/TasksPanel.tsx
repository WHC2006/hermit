/** Right-rail task panel driven by the shared trace/job store.
 *
 * Lists active and recent background jobs from the runtime (hot slots plus
 * bounded history projected by /api/trajectory), lets the user cancel them
 * and follows their streamed output tail from SSE job_output events or the
 * persisted per-job artifact endpoint.
 */
import { useEffect, useMemo, useState } from "react";
import {
  cancelJob,
  fetchJobOutputFull,
  fetchJobOutputTail,
  getTraceState,
  jobIsActive,
  subscribeTrace,
  type TrajectoryJob,
} from "./trace";

function statusText(j: TrajectoryJob): string {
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
    case "timed_out":
      return "已超时";
    case "interrupted":
      return "已中断";
    default:
      return j.status || "—";
  }
}

function kindText(kind?: string): string {
  if (kind === "shell") return "Shell";
  return kind || "任务";
}

function fmtDuration(j: TrajectoryJob): string {
  let ms: number | null = null;
  if (typeof j.duration_ms === "number") ms = j.duration_ms;
  else if (typeof j.running_ms === "number") ms = j.running_ms;
  else if (jobIsActive(j) && typeof j.started_at === "number")
    ms = Math.max(0, Date.now() - j.started_at);
  if (ms == null || !Number.isFinite(ms)) return "—";
  if (ms < 1000) return `${Math.round(ms)}ms`;
  if (ms < 60000) return `${(ms / 1000).toFixed(1)}s`;
  const m = Math.floor(ms / 60000);
  const s = Math.round((ms % 60000) / 1000);
  return `${m}m${s}s`;
}

export function TasksPanel() {
  const [, bump] = useState(0);
  const [busyId, setBusyId] = useState("");
  useEffect(() => subscribeTrace(() => bump((n) => n + 1)), []);
  const st = getTraceState();

  const active = useMemo(
    () =>
      st.jobs
        .filter(jobIsActive)
        .sort((a, b) => (a.started_at ?? 0) - (b.started_at ?? 0)),
    [st.jobs],
  );
  const recent = useMemo(
    () =>
      st.jobs
        .filter((j) => !jobIsActive(j))
        .sort(
          (a, b) =>
            (b.ended_at ?? b.started_at ?? 0) -
            (a.ended_at ?? a.started_at ?? 0),
        )
        .slice(0, 30),
    [st.jobs],
  );
  const bgCount = active.filter((j) => j.background).length;

  /* Pull the tail for running jobs that have streamed bytes but whose live
   * events started before this panel was opened. */
  const activeKey = active
    .map((j) => `${j.id}:${j.output_bytes ?? 0}`)
    .join(",");
  useEffect(() => {
    const s = getTraceState();
    for (const j of s.jobs) {
      if (!jobIsActive(j)) continue;
      if ((j.output_bytes ?? 0) <= 0) continue;
      const entry = s.jobOutputs[j.id];
      if (!entry || (!entry.loading && !entry.text)) {
        void fetchJobOutputTail(j.id);
      }
    }
  }, [activeKey]);

  const onCancel = async (id: string, force: boolean) => {
    if (busyId) return;
    setBusyId(id);
    try {
      await cancelJob(id, force);
    } finally {
      setBusyId("");
    }
  };

  const renderJob = (j: TrajectoryJob) => {
    const activeJob = jobIsActive(j);
    const outState = st.jobOutputs[j.id];
    const rawOut = outState?.text || j.output || "";
    const tail =
      rawOut.length > 2000 ? "…" + rawOut.slice(rawOut.length - 2000) : rawOut;
    const failed =
      j.status === "failed" ||
      j.status === "timed_out" ||
      (typeof j.exit_code === "number" && j.exit_code !== 0);
    return (
      <div
        key={j.id}
        className={`tasks-job${activeJob ? " is-active" : ""}${
          j.background ? " is-bg" : ""
        }`}
      >
        <div className="tasks-job__top">
          <strong>{kindText(j.kind)}</strong>
          <code className="tasks-job__id" title={j.id}>
            {j.id}
          </code>
          <span
            className={`tasks-job__badge${
              failed
                ? " is-fail"
                : activeJob
                  ? " is-live"
                  : ""
            }`}
          >
            {statusText(j)}
          </span>
          {j.background ? (
            <span className="tasks-job__badge is-bg">后台</span>
          ) : activeJob ? (
            <span className="tasks-job__badge" title="会阻塞当前回合结束">
              阻塞前台
            </span>
          ) : null}
          {j.workspace_exclusive ? (
            <span className="tasks-job__badge">工作区独占</span>
          ) : null}
          {j.timed_out ? (
            <span className="tasks-job__badge is-fail">超时</span>
          ) : null}
        </div>
        <div className="tasks-job__meta">
          <span>耗时 {fmtDuration(j)}</span>
          {typeof j.exit_code === "number" && !activeJob ? (
            <span>exit {j.exit_code}</span>
          ) : null}
          {j.resource ? <span>资源 {j.resource}</span> : null}
          {j.cancel_source ? <span>取消 {j.cancel_source}</span> : null}
          {typeof j.output_bytes === "number" && j.output_bytes > 0 ? (
            <span>{j.output_bytes} 字节输出</span>
          ) : null}
        </div>
        {j.summary && !tail ? (
          <div className="tasks-job__meta">
            <span>{j.summary}</span>
          </div>
        ) : null}
        {activeJob ? (
          <div className="tasks-job__actions">
            <button
              type="button"
              className="tasks-job__btn"
              disabled={busyId === j.id}
              onClick={() => void onCancel(j.id, false)}
            >
              停止
            </button>
            <button
              type="button"
              className="tasks-job__btn tasks-job__btn--danger"
              disabled={busyId === j.id}
              onClick={() => void onCancel(j.id, true)}
            >
              强制停止
            </button>
            <button
              type="button"
              className="tasks-job__btn"
              disabled={!!outState?.loading}
              onClick={() => void fetchJobOutputTail(j.id)}
            >
              {outState?.loading ? "读取中…" : "刷新输出"}
            </button>
          </div>
        ) : (
          <div className="tasks-job__actions">
            <button
              type="button"
              className="tasks-job__btn"
              disabled={!!outState?.loading}
              onClick={() => void fetchJobOutputFull(j.id)}
            >
              {outState?.loading ? "读取中…" : "加载输出"}
            </button>
          </div>
        )}
        {outState?.error ? (
          <div className="tasks-job__meta" style={{ color: "#eb6f92" }}>
            输出加载失败：{outState.error}
          </div>
        ) : null}
        {tail ? <pre className="tasks-job__out">{tail}</pre> : null}
      </div>
    );
  };

  return (
    <div className="tasks-panel">
      <div className="tasks-panel__head">
        <span>
          {active.length
            ? `${active.length} 个进行中${
                bgCount ? `（${bgCount} 个后台）` : ""
              }`
            : "当前没有进行中的作业"}
        </span>
        <span>最近 {recent.length}</span>
      </div>
      {!active.length && !recent.length ? (
        <p className="tasks-panel__empty">
          后台作业与 Shell 任务会显示在这里；后台作业不会阻塞回合或锁定工作区。
        </p>
      ) : null}
      {active.map(renderJob)}
      {active.length && recent.length ? (
        <div className="tasks-panel__head">
          <span>最近完成</span>
        </div>
      ) : null}
      {recent.map(renderJob)}
    </div>
  );
}
