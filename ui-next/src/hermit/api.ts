/** Minimal cst-webui/1 client for the Hermit OpenUI-based shell. */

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

export type HermitSideAsk = {
  id?: string | null;
  busy?: boolean;
  has_answer?: boolean;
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
  context_tokens?: number;
  todo?: string;
  usage?: HermitUsage;
  turn_usage?: HermitUsage;
  model_info?: { label?: string; context?: number };
  version?: string;
  side_ask?: HermitSideAsk;
};

export type HermitMessage = {
  role?: string;
  content?: string;
  text?: string;
  tool_calls?: unknown;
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

async function req<T>(method: string, path: string, body?: unknown): Promise<T> {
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

export const hermitApi = {
  state: () => req<HermitState>("GET", "/api/state"),
  session: (from = 0) => req<HermitSessionSnap>("GET", `/api/session?from=${from}`),
  sessions: () => req<HermitSessionList>("GET", "/api/sessions"),
  newSession: () => req<{ session?: string }>("POST", "/api/sessions/new", {}),
  switchSession: (id: string) => req("POST", "/api/sessions/switch", { id }),
  turn: (text: string) => req("POST", "/api/turn", { text }),
  cancel: () => req("POST", "/api/cancel", {}),
  config: (patch: Record<string, unknown>) => req("POST", "/api/config", patch),
  permission: (id: number, answer: string) =>
    req("POST", "/api/permission", { id, answer }),
  askUser: (id: number, text: string) =>
    req("POST", "/api/ask_user", { id, text }),
  /** Read-only context fork (旁问). */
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
};

export function eventsUrl(since?: number): string {
  const q = new URLSearchParams();
  if (since != null) q.set("since", String(since));
  const t = token();
  if (t) q.set("token", t);
  const qs = q.toString();
  return `/api/events${qs ? `?${qs}` : ""}`;
}
