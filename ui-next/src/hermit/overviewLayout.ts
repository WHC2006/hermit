/** Pure layout math for the TraceView time overview.
 *
 * Two modes share one Bar shape:
 * - sequence: bars are ordered by record order and their width encodes duration
 *   (untimed records stay a narrow marker).
 * - real: an actual time axis where long idle gaps are compressed to a fixed
 *   width and labelled, while active spans stay proportional to elapsed time.
 *
 * Background jobs live on their own lane (lane 3). Truly overlapping timed
 * jobs use two staggered sub-rows; queued/untimed markers line up in one row
 * after the time axis so they never stack vertically. Zoom scales active time
 * (real mode) or the whole sequence uniformly around the pointer anchor. */
import type { TrajectoryJob, TrajectoryRecord } from "./trace";

export type OverviewMode = "sequence" | "real";

export type Bar = {
  id: string;
  rec?: TrajectoryRecord;
  job?: TrajectoryJob;
  lane: number;
  sub: number;
  x: number;
  w: number;
  t0: number | null;
  t1: number | null;
  dur: number | null;
  timed: boolean;
  isJob: boolean;
  isQueued: boolean;
  /** Compressed idle gaps crossed by a job span (relative to bar x). */
  breaks: { x: number; w: number }[];
};

export type TickMark = {
  x: number;
  ts: number;
  kind: "start" | "end" | "mid";
};

export type IdleGap = {
  x: number;
  w: number;
  t0: number;
  t1: number;
  ms: number;
};

export type TimeSegment = {
  t0: number;
  t1: number;
  x0: number;
  x1: number;
  idle: boolean;
};

export type OverviewLayout = {
  bars: Bar[];
  ticks: TickMark[];
  idle: IdleGap[];
  /** Time <-> x mapping segments (real mode only). */
  segments: TimeSegment[];
  innerW: number;
};

export const OVERVIEW_MIN_ZOOM = 0.5;
export const OVERVIEW_MAX_ZOOM = 24;

const PAD_X = 8;
const SEQ_MIN_W = 6;
const SEQ_MAX_W = 150;
const SEQ_GAP = 5;
const REAL_MAX_ACTIVE_W = 2200;
const REAL_MAX_SCALE = 0.8;
const REAL_IDLE_W = 28;
const MARKER_W = 8;
const MARKER_STEP = 12;

function isFiniteNum(v: unknown): v is number {
  return typeof v === "number" && Number.isFinite(v);
}

export function recStartMs(r: TrajectoryRecord): number | null {
  if (isFiniteNum(r.started_at)) return r.started_at;
  if (isFiniteNum(r.ts)) return r.ts;
  return null;
}

export function recSpanMs(
  r: TrajectoryRecord,
  now: number,
): { t0: number | null; t1: number | null; dur: number | null; timed: boolean } {
  const start = recStartMs(r);
  let dur: number | null = null;
  if (isFiniteNum(r.duration_ms) && r.duration_ms >= 0) {
    dur = r.duration_ms;
  } else if (isFiniteNum(r.started_at) && isFiniteNum(r.ended_at)) {
    dur = Math.max(0, r.ended_at - r.started_at);
  } else if (
    start != null &&
    (r.running || r.status === "running" || r.status === "live")
  ) {
    dur = Math.max(0, now - start);
  }
  if (start == null) return { t0: null, t1: null, dur, timed: dur != null };
  if (dur == null) return { t0: start, t1: start, dur: null, timed: false };
  return { t0: start, t1: start + dur, dur, timed: true };
}

export function jobSpanMs(
  j: TrajectoryJob,
  now: number,
): { t0: number | null; t1: number | null; dur: number | null; queued: boolean } {
  const start = isFiniteNum(j.started_at) ? j.started_at : null;
  const active =
    j.status === "running" || j.status === "running_protected";
  if (start == null) {
    return {
      t0: null,
      t1: null,
      dur: null,
      queued: j.status === "queued",
    };
  }
  let end: number | null = null;
  if (isFiniteNum(j.ended_at)) end = Math.max(start, j.ended_at);
  else if (isFiniteNum(j.duration_ms)) end = start + Math.max(0, j.duration_ms);
  else if (isFiniteNum(j.running_ms)) end = start + Math.max(0, j.running_ms);
  if (active || end == null) end = Math.max(end ?? start, now);
  const dur = Math.max(0, end - start);
  return { t0: start, t1: end, dur, queued: false };
}

function laneOf(kind?: string): number {
  if (kind === "reasoning" || kind === "assistant" || kind === "error")
    return 1;
  if (kind === "tool") return 2;
  return 0;
}

/** Stagger only genuinely overlapping timed jobs; untimed/queued markers
 * stay in the top sub-row so they never appear as stacked boxes. */
function placeJobRows(items: Bar[]): void {
  const rows: { x0: number; x1: number }[][] = [[], []];
  const timed = items.filter((b) => b.timed && !b.isQueued);
  const sorted = [...timed].sort((a, b) => a.x - b.x);
  for (const b of sorted) {
    const x0 = b.x;
    const x1 = b.x + Math.max(b.w, 3);
    const hit0 = rows[0].some((iv) => x0 < iv.x1 + 2 && x1 > iv.x0 - 2);
    const hit1 = rows[1].some((iv) => x0 < iv.x1 + 2 && x1 > iv.x0 - 2);
    let chosen = 0;
    if (hit0 && !hit1) chosen = 1;
    else if (hit0 && hit1) {
      const end0 = rows[0].reduce((m, iv) => Math.max(m, iv.x1), 0);
      const end1 = rows[1].reduce((m, iv) => Math.max(m, iv.x1), 0);
      chosen = end0 <= end1 ? 0 : 1;
    }
    rows[chosen].push({ x0, x1 });
    b.sub = chosen;
  }
  for (const b of items) {
    if (!b.timed || b.isQueued) b.sub = 0;
  }
}

function makeScale(maxDur: number): (dur: number | null) => number {
  return (dur) => {
    if (dur == null) return SEQ_MIN_W;
    if (maxDur <= 0) return SEQ_MIN_W;
    const ratio = Math.max(0, Math.min(1, dur / maxDur));
    return SEQ_MIN_W + Math.sqrt(ratio) * (SEQ_MAX_W - SEQ_MIN_W);
  };
}

function layoutSequence(
  records: TrajectoryRecord[],
  jobs: TrajectoryJob[],
  now: number,
  zoom: number,
): OverviewLayout {
  const bars: Bar[] = [];
  const recordsSpan = records.map((r) => recSpanMs(r, now));
  let maxDur = 0;
  for (const s of recordsSpan) {
    if (s.dur != null) maxDur = Math.max(maxDur, s.dur);
  }
  const jobSpan = jobs.map((j) => jobSpanMs(j, now));
  for (const s of jobSpan) {
    if (s.dur != null) maxDur = Math.max(maxDur, s.dur);
  }
  const baseWidthFor = makeScale(maxDur);
  const widthFor = (dur: number | null): number =>
    baseWidthFor(dur) * zoom;
  const gap = Math.max(2, SEQ_GAP * zoom);

  let cursor = PAD_X;
  const recXs: number[] = [];
  const recT0s: (number | null)[] = [];
  records.forEach((r, i) => {
    const s = recordsSpan[i];
    const w = widthFor(s.dur);
    const x = cursor;
    recXs.push(x);
    recT0s.push(s.t0);
    bars.push({
      id: r.id,
      rec: r,
      lane: laneOf(r.kind),
      sub: 0,
      x,
      w,
      t0: s.t0,
      t1: s.t1,
      dur: s.dur,
      timed: s.timed,
      isJob: false,
      isQueued: false,
      breaks: [],
    });
    cursor += w + gap;
  });
  const recordsEnd = records.length ? cursor - gap : PAD_X;

  let markerX = recordsEnd + 4;
  const jobBars: Bar[] = jobs.map((j, i) => {
    const s = jobSpan[i];
    const timed = s.t0 != null && s.dur != null;
    const untimed = !timed;
    const w = untimed ? MARKER_W : widthFor(s.dur);
    let x = markerX;
    if (untimed) {
      markerX += MARKER_STEP;
    } else if (s.t0 != null) {
      let anchor = -1;
      let anchorT = -Infinity;
      for (let k = 0; k < recT0s.length; k++) {
        const t = recT0s[k];
        if (t != null && t <= s.t0 && t >= anchorT) {
          anchorT = t;
          anchor = k;
        }
      }
      x = anchor >= 0 ? recXs[anchor] : PAD_X;
    }
    return {
      id: `job:${j.id}`,
      job: j,
      lane: 3,
      sub: 0,
      x,
      w,
      t0: s.t0,
      t1: s.t1,
      dur: s.dur,
      timed,
      isJob: true,
      isQueued: s.queued,
      breaks: [],
    };
  });
  placeJobRows(jobBars);
  bars.push(...jobBars);

  let maxX = Math.max(recordsEnd, markerX);
  for (const b of jobBars) maxX = Math.max(maxX, b.x + b.w);
  return {
    bars,
    ticks: [],
    idle: [],
    segments: [],
    innerW: Math.max(480, maxX + 14),
  };
}

function mergeIntervals(
  items: { t0: number; t1: number }[],
): { t0: number; t1: number }[] {
  const sorted = [...items].sort((a, b) => a.t0 - b.t0 || a.t1 - b.t1);
  const out: { t0: number; t1: number }[] = [];
  for (const s of sorted) {
    const last = out[out.length - 1];
    if (!last || s.t0 > last.t1) out.push({ t0: s.t0, t1: s.t1 });
    else last.t1 = Math.max(last.t1, s.t1);
  }
  return out;
}

function layoutReal(
  records: TrajectoryRecord[],
  jobs: TrajectoryJob[],
  now: number,
  zoom: number,
): OverviewLayout {
  const recSpans = records.map((r) => recSpanMs(r, now));
  const jobSpans = jobs.map((j) => jobSpanMs(j, now));
  const recIntervals: { t0: number; t1: number }[] = [];
  const allIntervals: { t0: number; t1: number }[] = [];
  for (const s of recSpans) {
    if (s.t0 == null) continue;
    const iv = { t0: s.t0, t1: Math.max(s.t0, s.t1 ?? s.t0) };
    recIntervals.push(iv);
    allIntervals.push(iv);
  }
  for (const s of jobSpans) {
    if (s.t0 == null) continue;
    allIntervals.push({
      t0: s.t0,
      t1: Math.max(s.t0, s.t1 ?? s.t0),
    });
  }

  const allBusy = mergeIntervals(allIntervals);
  if (!allBusy.length) {
    /* Only untimed/queued entries: fall back to the sequence layout so they
     * remain visible and clickable. */
    return layoutSequence(records, jobs, now, zoom);
  }
  const recBusy = mergeIntervals(recIntervals);
  /* Compress gaps with no foreground records even when a background job is
   * still running: the job bar spans the compressed gap with break marks so
   * long background work does not squash every foreground event. */
  const activeBusy = recBusy.length ? recBusy : allBusy;
  const minT = allBusy[0].t0;
  const maxT = allBusy[allBusy.length - 1].t1;

  let totalActive = 0;
  for (const b of activeBusy) totalActive += Math.max(0, b.t1 - b.t0);
  const baseScale =
    totalActive > 0
      ? Math.min(REAL_MAX_SCALE, REAL_MAX_ACTIVE_W / totalActive)
      : REAL_MAX_SCALE;
  const scale = baseScale * zoom;
  const idleThreshold = Math.max(
    300,
    Math.min(5000, Math.max(100, totalActive * 0.2)),
  );

  const segments: TimeSegment[] = [];
  let x = PAD_X;
  const pushGap = (a: number, b: number) => {
    if (b <= a) return;
    const gap = b - a;
    const gapW = gap > idleThreshold ? REAL_IDLE_W * zoom : gap * scale;
    segments.push({
      t0: a,
      t1: b,
      x0: x,
      x1: x + gapW,
      idle: gap > idleThreshold,
    });
    x += gapW;
  };
  const pushActive = (a: number, b: number) => {
    const dur = Math.max(0, b - a);
    const w = dur * scale;
    segments.push({ t0: a, t1: b, x0: x, x1: x + w, idle: false });
    x += w;
  };
  if (recBusy.length) {
    pushGap(minT, recBusy[0].t0);
    recBusy.forEach((b, i) => {
      if (i > 0) pushGap(recBusy[i - 1].t1, b.t0);
      pushActive(b.t0, b.t1);
    });
    pushGap(recBusy[recBusy.length - 1].t1, maxT);
  } else {
    allBusy.forEach((b, i) => {
      if (i > 0) pushGap(allBusy[i - 1].t1, b.t0);
      pushActive(b.t0, b.t1);
    });
  }
  const axisEnd = x;

  const xAt = (t: number, isEnd: boolean): number => {
    if (t <= segments[0].t0) return segments[0].x0;
    for (const seg of segments) {
      if (t >= seg.t0 && t <= seg.t1) {
        if (seg.t1 <= seg.t0) return isEnd ? seg.x1 : seg.x0;
        const f = (t - seg.t0) / (seg.t1 - seg.t0);
        return seg.x0 + f * (seg.x1 - seg.x0);
      }
    }
    return axisEnd;
  };

  const idleSegs = segments.filter((s) => s.idle);
  const idle: IdleGap[] = idleSegs.map((s) => ({
    x: s.x0,
    w: s.x1 - s.x0,
    t0: s.t0,
    t1: s.t1,
    ms: s.t1 - s.t0,
  }));

  const bars: Bar[] = [];
  const pushBreaks = (x0: number, x1: number): { x: number; w: number }[] => {
    const out: { x: number; w: number }[] = [];
    for (const s of idleSegs) {
      const lo = Math.max(x0, s.x0);
      const hi = Math.min(x1, s.x1);
      if (hi - lo > 0.5) out.push({ x: lo - x0, w: hi - lo });
    }
    return out;
  };

  records.forEach((r, i) => {
    const s = recSpans[i];
    if (s.t0 == null) return;
    const t1 = Math.max(s.t0, s.t1 ?? s.t0);
    const x0 = xAt(s.t0, false);
    const rawX1 = xAt(t1, true);
    const w = Math.max(3, rawX1 - x0);
    bars.push({
      id: r.id,
      rec: r,
      lane: laneOf(r.kind),
      sub: 0,
      x: x0,
      w,
      t0: s.t0,
      t1,
      dur: s.dur,
      timed: s.timed,
      isJob: false,
      isQueued: false,
      breaks: pushBreaks(x0, rawX1),
    });
  });

  let markerX = axisEnd + 6;
  const jobBars: Bar[] = [];
  for (let i = 0; i < jobs.length; i++) {
    const j = jobs[i];
    const s = jobSpans[i];
    let x0: number;
    let rawX1: number;
    let t0 = s.t0;
    let t1 = s.t1;
    const queued = s.queued;
    const untimed = s.t0 == null || t1 == null;
    if (untimed) {
      x0 = markerX;
      markerX += MARKER_STEP;
      rawX1 = x0 + MARKER_W;
      t0 = s.t0;
      t1 = s.t1;
    } else {
      x0 = xAt(s.t0!, false);
      rawX1 = xAt(Math.max(s.t0!, t1!), true);
    }
    const w = untimed ? MARKER_W : Math.max(3, rawX1 - x0);
    jobBars.push({
      id: `job:${j.id}`,
      job: j,
      lane: 3,
      sub: 0,
      x: x0,
      w,
      t0,
      t1,
      dur: s.dur,
      timed: !untimed,
      isJob: true,
      isQueued: queued,
      breaks: untimed ? [] : pushBreaks(x0, rawX1),
    });
  }
  placeJobRows(jobBars);
  bars.push(...jobBars);

  let maxX = Math.max(axisEnd, markerX);
  for (const b of bars) maxX = Math.max(maxX, b.x + b.w);

  /* Clock ticks on active span boundaries, plus a sparse midpoint on wide
   * spans so long steps are readable without crowding. */
  const ticks: TickMark[] = [];
  const addTick = (ts: number, kind: TickMark["kind"]) => {
    const tx = xAt(ts, kind === "end");
    const last = ticks[ticks.length - 1];
    if (last && Math.abs(last.x - tx) < 56) {
      if (kind === "end") {
        last.x = tx;
        last.ts = ts;
        last.kind = "end";
      }
      return;
    }
    ticks.push({ x: tx, ts, kind });
  };
  for (const b of activeBusy) {
    const bx0 = xAt(b.t0, false);
    const bx1 = xAt(b.t1, true);
    addTick(b.t0, "start");
    if (bx1 - bx0 > 260) {
      addTick((b.t0 + b.t1) / 2, "mid");
    }
  }
  addTick(maxT, "end");

  return {
    bars,
    ticks,
    idle,
    segments,
    innerW: Math.max(480, maxX + 18),
  };
}

export function layoutOverview(
  mode: OverviewMode,
  records: TrajectoryRecord[],
  jobs: TrajectoryJob[],
  now: number,
  zoom = 1,
): OverviewLayout {
  const z = Math.max(OVERVIEW_MIN_ZOOM, Math.min(OVERVIEW_MAX_ZOOM, zoom || 1));
  return mode === "real"
    ? layoutReal(records, jobs, now, z)
    : layoutSequence(records, jobs, now, z);
}

/** Map a content x coordinate to a timestamp (real mode), null if untimed. */
export function timeAtX(layout: OverviewLayout, x: number): number | null {
  const segs = layout.segments;
  if (!segs.length) return null;
  if (x <= segs[0].x0) return segs[0].t0;
  for (const seg of segs) {
    if (x <= seg.x1) {
      if (seg.x1 <= seg.x0) return seg.t0;
      const f = Math.max(0, Math.min(1, (x - seg.x0) / (seg.x1 - seg.x0)));
      return seg.t0 + f * (seg.t1 - seg.t0);
    }
  }
  const last = segs[segs.length - 1];
  return last.t1;
}

/** Map a timestamp to a content x coordinate (real mode), null if untimed. */
export function xAtTime(layout: OverviewLayout, t: number): number | null {
  const segs = layout.segments;
  if (!segs.length) return null;
  if (t <= segs[0].t0) return segs[0].x0;
  for (const seg of segs) {
    if (t >= seg.t0 && t <= seg.t1) {
      if (seg.t1 <= seg.t0) return seg.x0;
      const f = Math.max(0, Math.min(1, (t - seg.t0) / (seg.t1 - seg.t0)));
      return seg.x0 + f * (seg.x1 - seg.x0);
    }
  }
  const last = segs[segs.length - 1];
  return last.x1;
}
