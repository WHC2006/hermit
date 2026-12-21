/** Single reactive trajectory store for the open session.
 *
 * It is a pure projection over two streams: GET /api/trajectory (persistent
 * transcript + metrics) and the cst-webui/1 SSE bus (live turn events). No
 * component writes domain state here; Chat timeline and TraceView derive from
 * this snapshot so refresh, session switches and live streaming agree.
 */
import {
  hermitApi,
  type HermitTrajectory,
  type HermitTrajectoryJob,
  type HermitTrajectoryRecord,
} from "./api";
import { hermitEvents, type HermitEvent } from "./events";

export type TrajectoryJob = HermitTrajectoryJob;

export function jobIsActive(j: TrajectoryJob): boolean {
  return (
    j.status === "running" ||
    j.status === "queued" ||
    j.status === "running_protected"
  );
}

export type TrajectoryRecord = HermitTrajectoryRecord & {
  detail?: string;
  phase?: string;
  running?: boolean;
};

export type TrajectoryTurn = {
  turn: number;
  started_at?: number | null;
  ended_at?: number | null;
  duration_ms?: number | null;
  ok?: boolean | null;
  error?: string;
  records: TrajectoryRecord[];
};

export type TrajectoryRequest = {
  turn: number;
  step: number;
  model?: string;
  protocol?: string;
  started_at?: number | null;
  ended_at?: number | null;
  duration_ms?: number | null;
  ttft_ms?: number | null;
  ok?: boolean | null;
  finish_reason?: string;
  error?: string;
  usage?: Record<string, number | null | undefined>;
};

export type LiveTurn = {
  runId: number;
  turn: number;
  startedAt: number;
  endedAt: number | null;
  done: boolean;
  rc?: number;
  error?: string;
  durationMs?: number;
  step: number;
  records: TrajectoryRecord[];
};

export type JobOutputState = {
  text: string;
  nextOffset: number | null;
  total: number;
  loading: boolean;
  full: boolean;
  error?: string;
};

export type TraceState = {
  session: string;
  seq: number;
  busy: boolean;
  loaded: boolean;
  loading: boolean;
  error: string;
  generated_at: number;
  turns: TrajectoryTurn[];
  requests: TrajectoryRequest[];
  live: LiveTurn | null;
  jobs: TrajectoryJob[];
  jobOutputs: Record<string, JobOutputState>;
};

const state: TraceState = {
  session: "",
  seq: 0,
  busy: false,
  loaded: false,
  loading: false,
  error: "",
  generated_at: 0,
  turns: [],
  requests: [],
  live: null,
  jobs: [],
  jobOutputs: {},
};

type Listener = () => void;
const listeners = new Set<Listener>();
let notifyScheduled = false;
let loadToken = 0;
let reloadTimer: ReturnType<typeof setTimeout> | null = null;
let snapshotRefreshTimer: ReturnType<typeof setTimeout> | null = null;
let jobPollTimer: ReturnType<typeof setTimeout> | null = null;
let subscribed = false;
const JOB_POLL_MS = 2000;
const JOB_TEXT_MAX = 512 * 1024;
const jobDecoders = new Map<string, TextDecoder>();
const jobGapFetching = new Set<string>();

function clearJobPoll(): void {
  if (jobPollTimer) {
    clearTimeout(jobPollTimer);
    jobPollTimer = null;
  }
}

/** Poll the projection while any background job is queued/running so its
 * span grows live; stops as soon as every job has settled. */
function syncJobPoll(): void {
  if (jobPollTimer || !state.jobs.some(jobIsActive)) return;
  const sid = state.session;
  jobPollTimer = setTimeout(() => {
    jobPollTimer = null;
    if (!state.jobs.some(jobIsActive)) return;
    void loadTrace(sid || undefined);
  }, JOB_POLL_MS);
}

/** After a tool result (e.g. run_shell returning a running job_id) reload the
 * snapshot shortly so the new background job shows up without waiting for
 * the turn to finish. */
function scheduleSnapshotRefresh(delay = 350): void {
  if (snapshotRefreshTimer) clearTimeout(snapshotRefreshTimer);
  const sid = state.session;
  snapshotRefreshTimer = setTimeout(() => {
    snapshotRefreshTimer = null;
    void loadTrace(sid || undefined);
  }, delay);
}

function notifyNow() {
  notifyScheduled = false;
  for (const l of [...listeners]) {
    try {
      l();
    } catch {
      /* isolate subscribers */
    }
  }
}

/** Coalesce high-frequency deltas into one animation frame. */
export function scheduleTraceNotify(): void {
  if (notifyScheduled) return;
  notifyScheduled = true;
  if (typeof requestAnimationFrame === "function") {
    requestAnimationFrame(notifyNow);
  } else {
    setTimeout(notifyNow, 16);
  }
}

export function subscribeTrace(listener: Listener): () => void {
  listeners.add(listener);
  ensureSubscribed();
  return () => {
    listeners.delete(listener);
  };
}

export function getTraceState(): TraceState {
  return state;
}

function num(v: unknown): number | null {
  return typeof v === "number" && Number.isFinite(v) ? v : null;
}

function normalizeRecord(raw: HermitTrajectoryRecord): TrajectoryRecord {
  return {
    ...raw,
    id: String(raw.id || ""),
    kind: String(raw.kind || "note"),
    attachments: Array.isArray(raw.attachments) ? raw.attachments : [],
  };
}

function normalizeTurns(
  turns: HermitTrajectory["turns"],
): TrajectoryTurn[] {
  if (!Array.isArray(turns)) return [];
  return turns.map((t) => ({
    turn: Number(t.turn) || 0,
    started_at: num(t.started_at),
    ended_at: num(t.ended_at),
    duration_ms: num(t.duration_ms),
    ok: t.ok,
    error: t.error,
    records: (t.records || []).map(normalizeRecord),
  }));
}

function normalizeRequests(
  reqs: TrajectoryRequest[] | undefined,
): TrajectoryRequest[] {
  if (!Array.isArray(reqs)) return [];
  return reqs.map((r) => ({ ...r }));
}

export function normalizeJob(raw: unknown): TrajectoryJob | null {
  if (!raw || typeof raw !== "object") return null;
  const j = raw as Record<string, unknown>;
  const id =
    typeof j.id === "string" && j.id
      ? j.id
      : typeof j.job_id === "string" && j.job_id
        ? j.job_id
        : "";
  if (!id) return null;
  return {
    ...(j as HermitTrajectoryJob),
    id,
    kind: typeof j.kind === "string" ? j.kind : "job",
    status: typeof j.status === "string" ? j.status : "",
    resource: typeof j.resource === "string" ? j.resource : undefined,
    summary: typeof j.summary === "string" ? j.summary : undefined,
    cancel_source:
      typeof j.cancel_source === "string" ? j.cancel_source : undefined,
    background: j.background === true ? true : undefined,
    timed_out: j.timed_out === true ? true : undefined,
    workspace_exclusive:
      j.workspace_exclusive === true ? true : undefined,
    started_at: num(j.started_at),
    ended_at: num(j.ended_at),
    duration_ms: num(j.duration_ms),
    running_ms: num(j.running_ms),
    exit_code: num(j.exit_code),
    output_bytes: num(j.output_bytes),
    output: typeof j.output === "string" ? j.output : undefined,
    artifact: typeof j.artifact === "string" ? j.artifact : undefined,
    next_offset: num(j.next_offset),
  };
}

function normalizeJobs(jobs: HermitTrajectoryJob[] | undefined): TrajectoryJob[] {
  if (!Array.isArray(jobs)) return [];
  return jobs
    .map((j) => normalizeJob(j))
    .filter((j): j is TrajectoryJob => !!j);
}

function mergeJobs(next: TrajectoryJob[]): TrajectoryJob[] {
  const byId = new Map<string, TrajectoryJob>();
  for (const j of next) byId.set(j.id, j);
  /* Keep live jobs that a snapshot has not persisted yet so SSE-created rows
   * do not blink out between polls. */
  for (const old of state.jobs) {
    if (byId.has(old.id)) continue;
    if (jobIsActive(old)) byId.set(old.id, old);
  }
  return [...byId.values()];
}

/** Load a full projection snapshot. `session` omitted means the open session. */
export async function loadTrace(session?: string | null): Promise<void> {
  ensureSubscribed();
  const token = ++loadToken;
  state.loading = true;
  scheduleTraceNotify();
  try {
    const data = await hermitApi.trajectory(session || undefined);
    if (token !== loadToken) return;
    state.session = data.session || session || state.session;
    state.seq = Number(data.seq) || 0;
    state.busy = !!data.busy;
    state.generated_at = Number(data.generated_at) || Date.now();
    state.turns = normalizeTurns(data.turns);
    state.requests = normalizeRequests(data.requests);
    state.jobs = mergeJobs(normalizeJobs(data.jobs));
    state.loaded = true;
    state.error = "";
    /* A finished live turn has been persisted: once the snapshot has it we
     * can drop the live copy (no duplicate tail). Keep a running turn. */
    if (state.live && (state.live.done || !state.busy)) state.live = null;
  } catch (e) {
    if (token !== loadToken) return;
    state.error = e instanceof Error ? e.message : String(e);
    state.loaded = true;
  } finally {
    if (token === loadToken) {
      state.loading = false;
      scheduleTraceNotify();
      syncJobPoll();
    }
  }
}

export function resetTrace(session?: string | null): void {
  loadToken++;
  clearJobPoll();
  if (snapshotRefreshTimer) {
    clearTimeout(snapshotRefreshTimer);
    snapshotRefreshTimer = null;
  }
  state.session = session || "";
  state.seq = 0;
  state.busy = false;
  state.loaded = false;
  state.loading = false;
  state.error = "";
  state.turns = [];
  state.requests = [];
  state.live = null;
  state.jobs = [];
  state.jobOutputs = {};
  jobDecoders.clear();
  jobGapFetching.clear();
  scheduleTraceNotify();
}

function getJobOutput(id: string): JobOutputState {
  let entry = state.jobOutputs[id];
  if (!entry) {
    entry = { text: "", nextOffset: null, total: 0, loading: false, full: false };
    state.jobOutputs[id] = entry;
  }
  return entry;
}

function trimJobText(entry: JobOutputState): void {
  if (entry.text.length > JOB_TEXT_MAX) {
    entry.text = entry.text.slice(entry.text.length - JOB_TEXT_MAX);
  }
}

function decodeB64Bytes(b64: string): Uint8Array | null {
  if (!b64) return new Uint8Array(0);
  try {
    const bin = atob(b64);
    const out = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
    return out;
  } catch {
    return null;
  }
}

function appendJobBytes(
  id: string,
  bytes: Uint8Array,
  offset: number | null,
  totalHint?: number | null,
  replace = false,
): void {
  const entry = getJobOutput(id);
  if (replace) {
    entry.text = "";
    entry.full = false;
    jobDecoders.delete(id);
  }
  const decoder =
    jobDecoders.get(id) || new TextDecoder("utf-8", { fatal: false });
  jobDecoders.set(id, decoder);
  if (replace) {
    entry.text += decoder.decode(bytes, { stream: false });
    if (offset != null) entry.nextOffset = offset + bytes.length;
    else entry.nextOffset = bytes.length;
    entry.total = Math.max(entry.total, totalHint ?? 0, entry.nextOffset ?? 0);
    trimJobText(entry);
    return;
  }
  if (
    offset != null &&
    entry.nextOffset != null &&
    offset < entry.nextOffset
  ) {
    /* Duplicate/replayed chunk: ignore. */
    return;
  }
  if (
    offset != null &&
    entry.nextOffset != null &&
    offset > entry.nextOffset
  ) {
    /* Gap: let the artifact endpoint fill it in. */
    void fetchJobOutputTail(id);
    return;
  }
  entry.text += decoder.decode(bytes, { stream: true });
  if (offset != null) entry.nextOffset = offset + bytes.length;
  else entry.nextOffset = (entry.nextOffset ?? 0) + bytes.length;
  if (totalHint != null) entry.total = Math.max(entry.total, totalHint);
  entry.total = Math.max(entry.total, entry.nextOffset ?? 0);
  trimJobText(entry);
}

function upsertJob(job: TrajectoryJob): TrajectoryJob {
  const idx = state.jobs.findIndex((j) => j.id === job.id);
  if (idx >= 0) {
    const merged = { ...state.jobs[idx] };
    for (const [k, v] of Object.entries(job)) {
      if (v !== undefined) (merged as Record<string, unknown>)[k] = v;
    }
    state.jobs = state.jobs.map((old, i) => (i === idx ? merged : old));
    return merged;
  }
  state.jobs = [...state.jobs, job];
  return job;
}

/** Pull the tail (or a byte range) of a job's persisted output artifact. */
export async function fetchJobOutputTail(jobId: string, fromOffset?: number): Promise<void> {
  if (!jobId || jobGapFetching.has(jobId)) return;
  jobGapFetching.add(jobId);
  const entry = getJobOutput(jobId);
  entry.loading = true;
  entry.error = undefined;
  scheduleTraceNotify();
  try {
    const known = state.jobs.find((j) => j.id === jobId);
    let start = fromOffset;
    if (start == null) {
      const total = known?.output_bytes ?? entry.total;
      start = total > 65536 ? Math.max(0, total - 65536) : 0;
    }
    const firstPass = fromOffset == null;
    let offset = start;
    for (let page = 0; page < 4; page++) {
      const r = await hermitApi.jobOutput(jobId, offset, 65536);
      const bytes = decodeB64Bytes(r.data || "");
      if (!bytes) throw new Error("bad base64 output");
      if (firstPass && page === 0 && offset === 0) {
        appendJobBytes(jobId, bytes, r.offset ?? 0, r.total ?? null, true);
      } else {
        appendJobBytes(jobId, bytes, r.offset ?? offset, r.total ?? null, false);
      }
      entry.total = Math.max(entry.total, Number(r.total) || 0);
      const next = Number(r.next_offset ?? offset + bytes.length);
      entry.nextOffset = next;
      if (r.done || bytes.length === 0 || next <= offset) break;
      offset = next;
    }
    trimJobText(entry);
  } catch (e) {
    entry.error = e instanceof Error ? e.message : String(e);
    jobGapFetching.delete(jobId);
  } finally {
    entry.loading = false;
    jobGapFetching.delete(jobId);
    scheduleTraceNotify();
  }
}

/** Fetch as much of a job's output as possible (for the inspector). */
export async function fetchJobOutputFull(jobId: string): Promise<void> {
  if (!jobId || jobGapFetching.has(jobId)) return;
  jobGapFetching.add(jobId);
  const entry = getJobOutput(jobId);
  entry.loading = true;
  entry.error = undefined;
  scheduleTraceNotify();
  try {
    let offset = 0;
    let first = true;
    const chunks: Uint8Array[] = [];
    let total = 0;
    for (let page = 0; page < 8; page++) {
      const r = await hermitApi.jobOutput(jobId, offset, 262144);
      const bytes = decodeB64Bytes(r.data || "");
      if (!bytes) throw new Error("bad base64 output");
      if (first) {
        entry.text = "";
        entry.full = false;
      }
      first = false;
      chunks.push(bytes);
      total = Math.max(total, Number(r.total) || 0);
      offset = Number(r.next_offset ?? offset + bytes.length);
      if (r.done || bytes.length === 0) break;
      if (offset >= 2 * 1024 * 1024) break;
    }
    const merged = new Uint8Array(chunks.reduce((n, c) => n + c.length, 0));
    let at = 0;
    for (const c of chunks) {
      merged.set(c, at);
      at += c.length;
    }
    const decoder = new TextDecoder("utf-8", { fatal: false });
    entry.text = decoder.decode(merged);
    entry.nextOffset = offset;
    entry.total = Math.max(total, offset);
    entry.full = true;
    jobDecoders.delete(jobId);
    trimJobText(entry);
  } catch (e) {
    entry.error = e instanceof Error ? e.message : String(e);
  } finally {
    entry.loading = false;
    jobGapFetching.delete(jobId);
    scheduleTraceNotify();
  }
}

/** Explicitly cancel a job (or escalate a protected job with force). */
export async function cancelJob(jobId: string, force = false): Promise<boolean> {
  try {
    const r = await hermitApi.jobCancel(jobId, force);
    const job = state.jobs.find((j) => j.id === jobId);
    if (job && r.status) {
      const next = { ...job, status: r.status };
      state.jobs = state.jobs.map((j) => (j.id === jobId ? next : j));
    }
    scheduleTraceNotify();
    scheduleSnapshotRefresh(120);
    return !!r.ok;
  } catch {
    return false;
  }
}

function applyJobEvent(ev: HermitEvent): void {
  const type = String(ev.type || "");
  const jid =
    typeof ev.job_id === "string" && ev.job_id
      ? ev.job_id
      : typeof ev.id === "string"
        ? ev.id
        : "";
  if (!jid) return;
  if (type === "job_output") {
    const entry = getJobOutput(jid);
    const bytes = decodeB64Bytes(
      typeof ev.data === "string" ? ev.data : "",
    );
    if (!bytes) return;
    const rawOff = num(ev.offset);
    const rawBytes = num(ev.bytes);
    if (
      rawOff != null &&
      entry.nextOffset == null &&
      rawOff > 0 &&
      !entry.text
    ) {
      /* We joined mid-stream: pull the tail from the artifact; it already
       * contains this chunk (the runtime writes the artifact before the
       * event fires). */
      void fetchJobOutputTail(jid);
    } else if (rawOff != null && entry.nextOffset != null && rawOff > entry.nextOffset) {
      void fetchJobOutputTail(jid, entry.nextOffset);
    } else {
      appendJobBytes(
        jid,
        bytes,
        rawOff,
        rawOff != null && rawBytes != null ? rawOff + rawBytes : null,
        false,
      );
    }
    const job = state.jobs.find((j) => j.id === jid);
    if (job) {
      const total = Math.max(
        job.output_bytes ?? 0,
        entry.total,
        rawOff != null && rawBytes != null ? rawOff + rawBytes : 0,
      );
      if (total !== job.output_bytes) {
        const next = { ...job, output_bytes: total };
        state.jobs = state.jobs.map((j) => (j.id === jid ? next : j));
      }
    }
    return;
  }
  if (type === "job_finished") {
    const decoder = jobDecoders.get(jid);
    if (decoder) {
      const tailText = decoder.decode();
      const entry = getJobOutput(jid);
      if (tailText) entry.text += tailText;
      jobDecoders.delete(jid);
    }
  }
  const normalized = normalizeJob(ev);
  if (normalized) {
    const existing = state.jobs.find((j) => j.id === jid);
    if (type === "job_finished" && existing) {
      normalized.kind = normalized.kind || existing.kind;
    }
    const merged = upsertJob(normalized);
    if (type === "job_finished") {
      const entry = getJobOutput(jid);
      entry.total = Math.max(entry.total, merged.output_bytes ?? 0);
    }
  }
  if (type === "job_finished" || type === "job_queued" || type === "job_started") {
    syncJobPoll();
  }
  if (type === "job_finished") scheduleSnapshotRefresh(250);
}

function ensureLive(ev: HermitEvent): LiveTurn {
  if (state.live && !state.live.done) return state.live;
  const runId = Number(ev.run_id) || 0;
  const turn = Number(ev.turn) || state.turns.length + 1;
  const ts = Number(ev.ts) || Date.now();
  state.live = {
    runId,
    turn,
    startedAt: ts,
    endedAt: null,
    done: false,
    step: Number(ev.step) || 0,
    records: [],
  };
  state.busy = true;
  return state.live;
}

function liveRecord(
  live: LiveTurn,
  id: string,
  kind: string,
  step: number,
): TrajectoryRecord {
  let rec = live.records.find((r) => r.id === id);
  if (rec) return rec;
  rec = {
    id,
    kind,
    turn: live.turn,
    step,
    status: "live",
    running: true,
    attachments: [],
  };
  live.records.push(rec);
  return rec;
}

function upsertRequest(ev: HermitEvent): void {
  const turn = Number(ev.turn) || 0;
  const step = Number(ev.step) || 0;
  const req: TrajectoryRequest = {
    turn,
    step,
    model: typeof ev.model === "string" ? ev.model : "",
    protocol: typeof ev.protocol === "string" ? ev.protocol : "",
    started_at: num(ev.started_at),
    ended_at: num(ev.ended_at),
    duration_ms: num(ev.duration_ms),
    ttft_ms: num(ev.ttft_ms),
    ok: typeof ev.ok === "boolean" ? ev.ok : null,
    finish_reason:
      typeof ev.finish_reason === "string" ? ev.finish_reason : undefined,
    error: typeof ev.error === "string" ? ev.error : undefined,
    usage:
      ev.usage && typeof ev.usage === "object"
        ? (ev.usage as TrajectoryRequest["usage"])
        : undefined,
  };
  const arr = state.requests;
  const i = arr.findIndex((r) => r.turn === turn && r.step === step);
  if (i >= 0) arr[i] = req;
  else arr.push(req);
}

function applyStepToLive(ev: HermitEvent, live: LiveTurn): void {
  upsertRequest(ev);
  const turn = Number(ev.turn) || live.turn;
  const step = Number(ev.step) || live.step;
  const started = num(ev.started_at);
  const ended = num(ev.ended_at);
  const dur = num(ev.duration_ms);
  const ttft = num(ev.ttft_ms);
  const model = typeof ev.model === "string" ? ev.model : null;
  const usage =
    ev.usage && typeof ev.usage === "object"
      ? (ev.usage as TrajectoryRecord["usage"])
      : null;
  for (const rec of live.records) {
    if (rec.turn !== turn || rec.step !== step) continue;
    if (rec.kind !== "reasoning" && rec.kind !== "assistant") continue;
    rec.started_at = started ?? rec.started_at ?? null;
    rec.ended_at = ended ?? rec.ended_at ?? null;
    rec.duration_ms = dur ?? rec.duration_ms ?? null;
    rec.ttft_ms = ttft ?? rec.ttft_ms ?? null;
    rec.model = model ?? rec.model ?? null;
    rec.usage = usage ?? rec.usage ?? null;
    if (rec.status === "live" || rec.running) {
      rec.status = "done";
      rec.running = false;
    }
  }
}

function applyEvent(ev: HermitEvent): void {
  const type = String(ev.type || "");
  if (type.startsWith("side_ask_") || ev.channel === "side_ask") return;
  if (type === "session") {
    const id = typeof ev.id === "string" ? ev.id : "";
    if (id && id !== state.session) {
      resetTrace(id);
      void loadTrace(id);
    }
    return;
  }
  if (type === "resync") {
    void loadTrace(state.session || undefined);
    return;
  }
  if (type === "turn_begin") {
    const runId = Number(ev.run_id) || 0;
    const turn = Number(ev.turn) || state.turns.length + 1;
    const ts = num(ev.ts) ?? Date.now();
    state.live = {
      runId,
      turn,
      startedAt: ts,
      endedAt: null,
      done: false,
      step: Number(ev.step) || 0,
      records: [
        {
          id: `live:user:${runId}:${turn}`,
          kind: "user",
          turn,
          step: 0,
          text: typeof ev.text === "string" ? ev.text : "",
          status: "done",
          ts,
          attachments: [],
        },
      ],
    };
    state.busy = true;
    return;
  }
  if (type === "think_delta") {
    if (typeof ev.text !== "string") return;
    const live = ensureLive(ev);
    const step = Number(ev.step) || live.step;
    live.step = step;
    const id = `live:reasoning:${live.runId}:${step}`;
    const rec = liveRecord(live, id, "reasoning", step);
    rec.text = (rec.text || "") + ev.text;
    rec.status = "live";
    rec.running = true;
    rec.ts = num(ev.ts) ?? rec.ts ?? null;
    return;
  }
  if (type === "assistant_delta") {
    if (typeof ev.text !== "string") return;
    const live = ensureLive(ev);
    const step = Number(ev.step) || live.step;
    live.step = step;
    const id = `live:assistant:${live.runId}:${step}`;
    const rec = liveRecord(live, id, "assistant", step);
    rec.text = (rec.text || "") + ev.text;
    rec.status = "live";
    rec.running = true;
    rec.ts = num(ev.ts) ?? rec.ts ?? null;
    for (const r of live.records) {
      if (r.turn === live.turn && r.step === step && r.kind === "reasoning") {
        r.status = "done";
        r.running = false;
      }
    }
    return;
  }
  if (type === "tool" || type === "tool_result") {
    const live = ensureLive(ev);
    const step = Number(ev.step) || live.step;
    live.step = step;
    const callId =
      typeof ev.id === "string" && ev.id
        ? ev.id
        : `anon:${Number(ev.seq) || 0}`;
    const id = `tool:${callId}`;
    const rec = liveRecord(live, id, "tool", step);
    rec.call_id = callId;
    rec.name = typeof ev.name === "string" ? ev.name : rec.name || "tool";
    if (ev.args && typeof ev.args === "object") rec.args = ev.args;
    if (rec.args && !rec.args_raw)
      rec.args_raw = JSON.stringify(rec.args, null, 2);
    if (typeof ev.detail === "string" && ev.detail) rec.detail = ev.detail;
    const ts = num(ev.ts);
    if (type === "tool") {
      rec.phase = typeof ev.phase === "string" ? ev.phase : "run";
      rec.status =
        rec.phase === "done" || rec.phase === "error" ? "done" : "running";
      rec.running = rec.status === "running";
      rec.started_at = rec.started_at ?? ts;
      rec.ts = rec.ts ?? ts;
      rec.error = rec.error ?? false;
    } else {
      rec.phase = "done";
      rec.result = typeof ev.out === "string" ? ev.out : String(ev.out ?? "");
      rec.exit = num(ev.exit);
      rec.truncated = !!ev.truncated;
      rec.error = rec.exit != null && rec.exit !== 0;
      rec.status = rec.error ? "error" : "done";
      rec.running = false;
      rec.duration_ms = num(ev.duration_ms) ?? rec.duration_ms ?? null;
      rec.ended_at = ts ?? rec.ended_at ?? null;
      if (rec.started_at == null && rec.duration_ms != null && ts != null)
        rec.started_at = ts - rec.duration_ms;
      for (const r of live.records) {
        if (r.turn === live.turn && r.step === step && r.kind === "reasoning") {
          r.status = "done";
          r.running = false;
        }
      }
      scheduleSnapshotRefresh();
    }
    return;
  }
  if (type === "step") {
    const live = ensureLive(ev);
    live.step = Number(ev.step) || live.step;
    applyStepToLive(ev, live);
    return;
  }
  if (type === "error") {
    const live = ensureLive(ev);
    const msg =
      typeof ev.message === "string" && ev.message
        ? ev.message
        : typeof ev.error === "string"
          ? ev.error
          : "unknown";
    const step = Number(ev.step) || live.step;
    const rec = liveRecord(live, `live:error:${live.runId}:${ev.seq || 0}`, "error", step);
    rec.text = msg;
    rec.status = "error";
    rec.running = false;
    rec.ts = num(ev.ts) ?? rec.ts ?? null;
    rec.error = true;
    return;
  }
  if (type === "turn_end") {
    const live = ensureLive(ev);
    live.done = true;
    live.endedAt = num(ev.ts) ?? Date.now();
    live.rc = Number(ev.rc) || 0;
    live.durationMs = num(ev.duration_ms) ?? undefined;
    if (typeof ev.error === "string" && ev.error) live.error = ev.error;
    for (const r of live.records) {
      if (r.running || r.status === "live" || r.status === "running") {
        r.running = false;
        r.status =
          live.rc !== 0 && r.kind !== "user" && r.kind !== "error"
            ? "error"
            : "done";
      }
    }
    state.busy = false;
    /* Give the transcript append a beat, then replace the live tail with the
     * persisted projection so the snapshot becomes the single source. */
    if (reloadTimer) clearTimeout(reloadTimer);
    const sid = state.session;
    reloadTimer = setTimeout(() => {
      reloadTimer = null;
      void loadTrace(sid || undefined);
    }, 160);
  }
}

function ensureSubscribed(): void {
  if (subscribed) return;
  subscribed = true;
  hermitEvents().subscribe((ev) => {
    const type = String(ev.type || "");
    if (
      type.startsWith("side_ask_") ||
      ev.channel === "side_ask" ||
      type === "state" ||
      type === "assistant_html" ||
      type === "status" ||
      type === "todo" ||
      type === "permission" ||
      type === "ask_user" ||
      type.startsWith("pty_")
    ) {
      if (type !== "session" && type !== "resync") return;
    }
    if (
      type === "job_queued" ||
      type === "job_started" ||
      type === "job_output" ||
      type === "job_finished"
    ) {
      applyJobEvent(ev);
      scheduleTraceNotify();
      return;
    }
    if (
      type === "turn_begin" ||
      type === "think_delta" ||
      type === "assistant_delta" ||
      type === "tool" ||
      type === "tool_result" ||
      type === "step" ||
      type === "turn_end" ||
      type === "error" ||
      type === "session" ||
      type === "resync"
    ) {
      applyEvent(ev);
      scheduleTraceNotify();
    }
  });
}

/** All turns with the live tail merged in, for rendering. */
export function displayTurns(s = state): TrajectoryTurn[] {
  if (!s.live) return s.turns;
  const live = s.live;
  const base = s.turns.map((t) => ({
    ...t,
    records: [...t.records],
  }));
  const target = base.find((t) => t.turn === live.turn);
  const add: TrajectoryRecord[] = [];
  for (const r of live.records) {
    const dup = target?.records.find(
      (b) =>
        b.id === r.id ||
        (b.kind === r.kind &&
          b.step === r.step &&
          b.kind === "tool" &&
          b.call_id === r.call_id) ||
        (b.kind === r.kind &&
          b.step === r.step &&
          (r.kind === "reasoning" || r.kind === "assistant") &&
          (b.text || "").startsWith((r.text || "").slice(0, 64))),
    );
    if (dup) {
      Object.assign(dup, { ...r, id: dup.id });
    } else {
      add.push(r);
    }
  }
  if (target) {
    target.records.push(...add);
    if (live.startedAt && !target.started_at)
      target.started_at = live.startedAt;
    if (live.endedAt) target.ended_at = live.endedAt;
    if (live.durationMs != null) target.duration_ms = live.durationMs;
  } else {
    base.push({
      turn: live.turn,
      started_at: live.startedAt,
      ended_at: live.endedAt,
      duration_ms: live.durationMs ?? null,
      ok: live.done ? live.rc === 0 : null,
      error: live.error,
      records: [...live.records],
    });
  }
  return base.sort((a, b) => a.turn - b.turn);
}

/** All records across persistent turns and the live tail. */
export function displayRecords(s = state): TrajectoryRecord[] {
  const out: TrajectoryRecord[] = [];
  for (const t of displayTurns(s)) {
    for (const r of t.records) out.push({ ...r, turn: t.turn });
  }
  return out;
}

export function traceTurnOfRecord(r: TrajectoryRecord): number {
  if (typeof r.turn === "number") return r.turn;
  return 0;
}
