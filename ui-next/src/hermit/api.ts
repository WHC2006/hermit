/** Minimal cst-webui/1 client for the Hermit OpenUI-based shell. */

import { isNativeEngine } from "./events";

export type HermitUsage = {
  requests?: number;
  prompt_tokens?: number;
  completion_tokens?: number;
  cached_tokens?: number;
  cache_miss_tokens?: number;
  cost?: number;
  priced?: boolean;
  currency?: string;
};

export type HermitMode = {
  id: string;
  label?: string;
  description?: string;
  source?: string;
  builtin?: boolean;
  max_steps?: number;
  tools_allow?: string;
  tools_deny?: string;
};

export type HermitPackageContrib = {
  tools?: { name?: string; description?: string; handler?: string }[];
  skills?: unknown[];
  hooks?: { event?: string; handler?: string }[];
  prompts?: { id?: string; file?: string; text?: string; position?: string }[];
  modes?: { id?: string; label?: string; description?: string }[];
  commands?: { name?: string; description?: string }[];
  settings?: unknown[];
};

export type HermitPackageSummary = {
  id: string;
  name?: string;
  version?: string;
  description?: string;
  author?: string;
  license?: string;
  homepage?: string;
  installed?: boolean;
  enabled?: boolean;
  loaded?: boolean;
  error?: string;
  load_error?: string;
  hook_error?: string;
  permissions?: string[];
  contributes?: HermitPackageContrib;
  runtime?: {
    engine?: string;
    api_version?: number;
    entry?: string;
    available?: boolean;
  };
  origin?: string;
  sha256?: string;
  installed_at?: string;
  dir?: string;
};

export type HermitPackages = {
  ok?: boolean;
  packages: HermitPackageSummary[];
  modes?: HermitMode[];
};

export type HermitPackageCommand = {
  package?: string;
  name: string;
  description?: string;
};

export type HermitSkillInfo = {
  name?: string;
  source?: string;
  desc?: string;
};

export type HermitExtensions = {
  enabled?: boolean;
  trusted?: boolean;
  skills?: HermitSkillInfo[];
  plugins?: unknown[];
  mcp?: unknown[];
};

export type HermitPackageInspect = HermitPackageSummary & {
  ok?: boolean;
  staged?: boolean;
  token?: string;
  sha256?: string;
  size?: number;
  conflicts?: string[];
};

export type HermitSideAsk = {
  id?: string | null;
  busy?: boolean;
  has_answer?: boolean;
};

export type HermitPendingAttachment = {
  label?: string;
  rel?: string;
};

export type HermitState = {
  protocol?: string;
  session?: string;
  busy?: boolean;
  status_busy?: boolean;
  plan_mode?: boolean;
  mode?: string;
  model?: string;
  provider?: string;
  approval?: string;
  workspace?: string;
  need_key?: boolean;
  key_set?: boolean;
  key_from?: string;
  api_base?: string;
  platform?: string;
  context_tokens?: number;
  todo?: string;
  usage?: HermitUsage;
  turn_usage?: HermitUsage;
  model_info?: { label?: string; context?: number };
  version?: string;
  side_ask?: HermitSideAsk;
  pending_images?: (string | HermitPendingAttachment)[];
};

export type HermitMessage = {
  role?: string;
  content?: string;
  text?: string;
  reasoning?: string;
  tool_calls?: unknown;
  tool_call_id?: string;
  tool_name?: string;
  out?: string;
  exit?: number;
  note?: boolean;
  tool_result?: boolean;
};

export type HermitUsageJson = {
  prompt?: number | null;
  completion?: number | null;
  cached?: number | null;
  cache_miss?: number | null;
  reasoning?: number | null;
  cost?: number | null;
};

export type HermitTrajectoryRecord = {
  id: string;
  kind: string;
  turn?: number;
  step?: number;
  text?: string;
  status?: string;
  ts?: number | null;
  started_at?: number | null;
  ended_at?: number | null;
  duration_ms?: number | null;
  ttft_ms?: number | null;
  model?: string | null;
  usage?: HermitUsageJson | null;
  call_id?: string;
  name?: string;
  args?: unknown;
  args_raw?: string | null;
  result?: string | null;
  exit?: number | null;
  error?: boolean | null;
  truncated?: boolean;
  attachments?: unknown[];
  note_kind?: string;
};

export type HermitTrajectoryTurn = {
  turn: number;
  started_at?: number | null;
  ended_at?: number | null;
  duration_ms?: number | null;
  ok?: boolean | null;
  error?: string;
  records?: HermitTrajectoryRecord[];
};

export type HermitTrajectoryRequest = {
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
  usage?: HermitUsageJson;
};

export type HermitTrajectoryJob = {
  id: string;
  kind?: string;
  status?: string;
  resource?: string;
  exit_code?: number | null;
  started_at?: number | null;
  ended_at?: number | null;
  duration_ms?: number | null;
  running_ms?: number | null;
  summary?: string;
  cancel_source?: string;
  background?: boolean;
  timed_out?: boolean;
  workspace_exclusive?: boolean;
  interruptible?: boolean;
  output_bytes?: number | null;
  artifact?: string;
  truncated?: boolean;
  output?: string;
  next_offset?: number | null;
  revision?: number;
  timeout_ms?: number;
  started_ms?: number | null;
};

export type HermitTaskJob = HermitTrajectoryJob & {
  job_id?: string;
  save_at?: number;
};

export type HermitTask = {
  version?: number;
  revision?: number;
  sequence?: number;
  goal?: string;
  status?: string;
  cancel_source?: string;
  summary?: string;
  read_only?: boolean;
  delegation?: boolean;
  paused?: boolean;
  saved_at?: number;
  jobs?: HermitTaskJob[];
  history?: HermitTaskJob[];
  completions?: {
    job_id?: string;
    kind?: string;
    status?: string;
    summary?: string;
    ms?: number;
    exit_code?: number;
  }[];
};

export type HermitJobOutput = {
  job_id?: string;
  offset?: number;
  bytes?: number;
  total?: number;
  data?: string;
  encoding?: string;
  next_offset?: number;
  done?: boolean;
};

export type HermitJobCancel = {
  ok?: boolean;
  status?: string;
  protected?: boolean;
  cancelled?: boolean;
};

export type HermitPtyInfo = {
  id: string;
  shell?: string;
  interpreter?: string;
  embedded?: boolean;
  cwd?: string;
  cols?: number;
  rows?: number;
  alive?: boolean;
  exited?: boolean;
  exit_code?: number;
  created_at?: number;
  last_active?: number;
  total_bytes?: number;
};

export type HermitPtyList = {
  count?: number;
  sessions?: HermitPtyInfo[];
};

export type HermitPtyAttach = HermitPtyInfo & {
  replay?: string;
  replay_offset?: number;
  offset?: number;
  reset?: boolean;
};

export type HermitToolSchema = {
  type?: string;
  properties?: Record<
    string,
    { type?: string; description?: string; [key: string]: unknown }
  >;
  required?: string[];
  [key: string]: unknown;
};

export type HermitToolInfo = {
  name: string;
  desc?: string;
  perm?: string;
  owner?: string;
  source?: string;
  active?: boolean;
  available?: boolean;
  why?: string;
  parameters?: HermitToolSchema;
};

export type HermitTools = {
  profile?: string;
  tools?: HermitToolInfo[];
};

export type HermitTrajectory = {
  version?: number;
  session?: string;
  seq?: number;
  busy?: boolean;
  generated_at?: number;
  requests?: HermitTrajectoryRequest[];
  turns?: HermitTrajectoryTurn[];
  jobs?: HermitTrajectoryJob[];
};

export type HermitSessionSnap = {
  session?: string;
  seq?: number;
  busy?: boolean;
  messages?: HermitMessage[];
  pending?: { type?: string; id?: number; tool?: string; detail?: string };
};

export type HermitSessionList = {
  current?: string;
  sessions?: { id: string; title?: string; messages?: number; mtime?: number }[];
};

export type HermitProvider = {
  name: string;
  api_base?: string;
  default_api_base?: string;
  api_base_custom?: boolean;
  model?: string;
  has_key?: boolean;
  key_from?: string;
  key_env?: string;
  source?: string;
  current?: boolean;
};

export type HermitProviders = {
  current?: string;
  providers?: HermitProvider[];
};

export type HermitModelEntry = {
  id: string;
  api?: boolean;
  label?: string;
  context?: number;
};

export type HermitModels = {
  provider?: string;
  current?: string;
  api_base?: string;
  key_set?: boolean;
  api_count?: number;
  error?: string;
  api_error?: string;
  auth?: boolean;
  models?: HermitModelEntry[];
};

export class ApiError extends Error {
  status: number;
  body: unknown;
  constructor(status: number, body: unknown) {
    const o = body as { error?: string; message?: string } | null;
    super((o && (o.error || o.message)) || `HTTP ${status}`);
    this.status = status;
    this.body = body;
  }
  get needKey() {
    const o = this.body as { need_key?: boolean } | null;
    return !!(o && o.need_key);
  }
}

function token(): string {
  try {
    const q = new URLSearchParams(location.search);
    let t = q.get("token");
    if (!t && location.hash.startsWith("#")) {
      t = new URLSearchParams(location.hash.slice(1)).get("token");
    }
    if (t) localStorage.setItem("hermit-token", t);
    if (!t) t = localStorage.getItem("hermit-token");
    return t || "";
  } catch {
    return "";
  }
}

function headers(extra?: HeadersInit): HeadersInit {
  const h: Record<string, string> = { Accept: "application/json" };
  const t = token();
  if (t) h.Authorization = `Bearer ${t}`;
  return { ...h, ...(extra as Record<string, string>) };
}

type NativeEngine = {
  request: (method: string, path: string, body: string) => string;
};

function nativeEngine(): NativeEngine | null {
  const w = window as unknown as { Engine?: NativeEngine };
  const e = w.Engine;
  return e && typeof e.request === "function" ? e : null;
}

function parseBody(text: string): unknown {
  if (!text) return null;
  try {
    return JSON.parse(text);
  } catch {
    return { raw: text };
  }
}

async function req<T>(method: string, path: string, body?: unknown): Promise<T> {
  const eng = nativeEngine();
  if (eng) {
    const raw = eng.request(
      method,
      path,
      body === undefined ? "" : JSON.stringify(body),
    );
    const r = JSON.parse(raw) as { status: number; body?: string };
    const data = parseBody(r.body || "");
    if (r.status < 200 || r.status >= 300) throw new ApiError(r.status, data);
    return data as T;
  }
  const opt: RequestInit = { method, headers: headers(), credentials: "same-origin" };
  if (body !== undefined) {
    opt.headers = headers({ "Content-Type": "application/json" });
    opt.body = JSON.stringify(body);
  }
  const r = await fetch(path, opt);
  const text = await r.text();
  let data: unknown = null;
  try {
    data = text ? JSON.parse(text) : null;
  } catch {
    data = { raw: text };
  }
  if (!r.ok) throw new ApiError(r.status, data);
  return data as T;
}

function fileToBase64(file: File): Promise<string> {
  return new Promise((resolve, reject) => {
    const r = new FileReader();
    r.onerror = () => reject(new Error("无法读取文件"));
    r.onload = () => {
      const s = String(r.result || "");
      const i = s.indexOf(",");
      resolve(i >= 0 ? s.slice(i + 1) : s);
    };
    r.readAsDataURL(file);
  });
}

export { isNativeEngine };

/** Authorization query token for URLs loaded by <img> (which cannot send an
 *  Authorization header). Empty when the UI has no token (in-process engine). */
export function attachUrl(rel: string): string {
  const clean = rel
    .split("/")
    .map((seg) => encodeURIComponent(seg))
    .join("/");
  const t = token();
  return `/api/attach/${clean}${t ? `?token=${encodeURIComponent(t)}` : ""}`;
}

export const hermitApi = {
  state: () => req<HermitState>("GET", "/api/state"),
  session: (from = 0) => req<HermitSessionSnap>("GET", `/api/session?from=${from}`),
  trajectory: (session?: string) =>
    req<HermitTrajectory>(
      "GET",
      `/api/trajectory${
        session ? `?session=${encodeURIComponent(session)}` : ""
      }`,
    ),
  tools: () => req<HermitTools>("GET", "/api/tools"),
  sessions: () => req<HermitSessionList>("GET", "/api/sessions"),
  newSession: () => req<{ session?: string }>("POST", "/api/sessions/new", {}),
  switchSession: (id: string) => req("POST", "/api/sessions/switch", { id }),
  turn: (text: string) =>
    req<{ ok?: boolean; run_id?: number }>("POST", "/api/turn", { text }),
  cancel: () => req("POST", "/api/cancel", {}),
  config: (patch: Record<string, unknown>) => req("POST", "/api/config", patch),
  settings: (patch: Record<string, unknown>) =>
    req("POST", "/api/settings", patch),
  modes: () => req<HermitMode[]>("GET", "/api/modes"),
  packages: () => req<HermitPackages>("GET", "/api/packages"),
  inspectPackage: async (file: File) =>
    req<HermitPackageInspect>(
      "POST",
      `/api/packages/inspect?name=${encodeURIComponent(file.name || "upload.hmpk")}`,
      { b64: await fileToBase64(file) },
    ),
  installPackage: (token: string) =>
    req<{ ok?: boolean; packages?: HermitPackageSummary[] }>(
      "POST",
      "/api/packages/install",
      { token, yes: true },
    ),
  enablePackage: (id: string, on: boolean) =>
    req<{ ok?: boolean; packages?: HermitPackageSummary[] }>(
      "POST",
      on ? "/api/packages/enable" : "/api/packages/disable",
      { id, on },
    ),
  removePackage: (id: string, purge = false) =>
    req<{ ok?: boolean; packages?: HermitPackageSummary[] }>(
      "POST",
      "/api/packages/remove",
      { id, purge },
    ),
  reloadPackages: () =>
    req<{ ok?: boolean; packages?: HermitPackageSummary[] }>(
      "POST",
      "/api/packages/reload",
      {},
    ),
  packageCommands: () =>
    req<{ ok?: boolean; commands?: HermitPackageCommand[] }>(
      "GET",
      "/api/packages/commands",
    ),
  runPackageCommand: (
    command: string,
    args: string[] = [],
    pkg?: string,
  ) =>
    req<{ ok?: boolean; output?: string }>("POST", "/api/packages/run", {
      command,
      args,
      ...(pkg ? { package: pkg } : {}),
    }),
  extensions: () => req<HermitExtensions>("GET", "/api/extensions"),
  attach: async (file: File): Promise<{ ok?: boolean }> => {
    const name = file.name || "file";
    if (nativeEngine()) {
      return req<{ ok?: boolean }>(
        "POST",
        `/api/attach?name=${encodeURIComponent(name)}`,
        { name, b64: await fileToBase64(file) },
      );
    }
    const r = await fetch(`/api/attach?name=${encodeURIComponent(name)}`, {
      method: "POST",
      headers: headers({ "Content-Type": "application/octet-stream" }),
      credentials: "same-origin",
      body: file,
    });
    const text = await r.text();
    let data: unknown = null;
    try {
      data = text ? JSON.parse(text) : null;
    } catch {
      data = { raw: text };
    }
    if (!r.ok) throw new ApiError(r.status, data);
    return data as { ok?: boolean };
  },
  clearAttachments: () => req("DELETE", "/api/attach"),
  runSkill: (name: string, task?: string) =>
    req<{ ok?: boolean; text?: string }>("POST", "/api/skill", {
      name,
      ...(task ? { task } : {}),
    }),
  providers: () => req<HermitProviders>("GET", "/api/providers"),
  models: (refresh = false) =>
    req<HermitModels>("GET", `/api/models${refresh ? "?refresh=1" : ""}`),
  setProvider: (name: string, key?: string, api_base?: string) =>
    req<{
      ok?: boolean;
      provider?: string;
      model?: string;
      api_base?: string;
      warning?: string;
    }>("POST", "/api/provider", {
      name,
      ...(key ? { key } : {}),
      ...(api_base !== undefined ? { api_base } : {}),
    }),
  setKey: (key: string) => req("POST", "/api/key", { key }),
  permission: (id: number, answer: string) =>
    req("POST", "/api/permission", { id, answer }),
  askUser: (id: number, text: string) =>
    req("POST", "/api/ask_user", { id, text }),
  sideAskStart: () =>
    req<{ id?: string; read_only?: boolean; seeded_messages?: number }>(
      "POST",
      "/api/side_ask/start",
      {},
    ),
  sideAskTurn: (text: string) =>
    req<{ ok?: boolean; id?: string }>("POST", "/api/side_ask/turn", { text }),
  sideAskInject: (text?: string) =>
    req<{ ok?: boolean; id?: string }>(
      "POST",
      "/api/side_ask/inject",
      text ? { text } : {},
    ),
  sideAskMessages: () =>
    req<{
      id?: string | null;
      seed_count?: number;
      messages?: { role?: string; content?: string }[];
    }>("GET", "/api/side_ask/messages"),
  task: () => req<HermitTask>("GET", "/api/task"),
  jobOutput: (jobId: string, offset = 0, limit = 65536) =>
    req<HermitJobOutput>(
      "GET",
      `/api/jobs/output?job_id=${encodeURIComponent(jobId)}&offset=${offset}&limit=${limit}`,
    ),
  jobCancel: (jobId: string, force = false) =>
    req<HermitJobCancel>("POST", "/api/jobs/cancel", {
      job_id: jobId,
      ...(force ? { force: true } : {}),
    }),
  pty: () => req<HermitPtyList>("GET", "/api/pty"),
  ptyOpen: (cols: number, rows: number, cwd?: string) =>
    req<HermitPtyInfo>(
      "POST",
      "/api/pty/open",
      cwd ? { cols, rows, cwd } : { cols, rows },
    ),
  ptyAttach: (id: string, offset?: number) =>
    req<HermitPtyAttach>(
      "POST",
      "/api/pty/attach",
      offset != null ? { id, offset } : { id },
    ),
  ptyInput: (id: string, data: string) =>
    req("POST", "/api/pty/input", { id, data }),
  ptyInputB64: (id: string, b64: string) =>
    req("POST", "/api/pty/input", { id, b64 }),
  ptyResize: (id: string, cols: number, rows: number) =>
    req("POST", "/api/pty/resize", { id, cols, rows }),
  ptyClose: (id: string) => req("POST", "/api/pty/close", { id }),
};

/** @deprecated Prefer hermitEvents() — kept for call sites that only need a URL. */
export function eventsUrl(since?: number): string {
  const q = new URLSearchParams();
  if (since != null) q.set("since", String(since));
  const t = token();
  if (t) q.set("token", t);
  const qs = q.toString();
  return `/api/events${qs ? `?${qs}` : ""}`;
}
