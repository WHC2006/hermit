/** IPC / mock bridge for Hermit desktop. */

export type SessionInfo = {
  id: string;
  title: string;
  updated_at: number;
  pinned?: boolean;
  folder?: string | null;
};

export type ConsentRequest = {
  id: string;
  tool: string;
  detail: string;
  preview?: string;
};

export type QuestionRequest = {
  id: string;
  question: string;
  options: string[];
};

export type AttachmentInfo = {
  id: string;
  name: string;
  path: string;
};

export type ProviderInfo = {
  name: string;
  model: string;
  has_key: boolean;
  key_from?: string;
};

export type UsageInfo = {
  prompt: number;
  out: number;
  cost: number;
  priced: boolean;
  pct: number;
};

export type BashRun = {
  id: string;
  command: string;
  status: string;
  output?: string;
  exit_code?: number;
  started_at: number;
  ended_at?: number;
};

export type ChatItem =
  | { kind: "user"; id: string; text: string; ts?: number }
  | { kind: "assistant"; id: string; text: string; ts?: number }
  | { kind: "thought"; id: string; text: string; ts?: number }
  | {
      kind: "tool";
      id: string;
      name: string;
      status: "running" | "ok" | "denied" | "error";
      detail: string;
      output?: string;
      exit_code?: number;
      ts?: number;
    };

export type EngineEvent =
  | { type: "assistant_delta"; text: string }
  | { type: "thought_delta"; text: string }
  | { type: "tool_start"; id: string; name: string; detail: string }
  | {
      type: "tool_end";
      id: string;
      status: "ok" | "denied" | "error";
      detail: string;
      output?: string;
      exit_code?: number;
    }
  | { type: "consent"; req: ConsentRequest }
  | { type: "question"; req: QuestionRequest }
  | { type: "todo"; text: string }
  | { type: "status"; message: string }
  | { type: "turn_end"; ok: boolean }
  | { type: "error"; message: string };

export type Settings = {
  provider: string;
  model: string;
  approval: "ask" | "auto" | "yolo";
  workspace: string;
  plan_mode?: boolean;
  api_key?: string;
  /** "" | low | medium | high | max */
  reasoning_effort?: string;
  font_size?: "s" | "m" | "l" | "xl";
  language?: "zh" | "en";
  native_titlebar?: boolean;
};

type Unlisten = () => void;

async function tryInvoke<T>(cmd: string, args?: Record<string, unknown>): Promise<T | null> {
  try {
    const { invoke } = await import("@tauri-apps/api/core");
    return await invoke<T>(cmd, args);
  } catch {
    return null;
  }
}

const mockSessions: SessionInfo[] = [
  {
    id: "s1",
    title: "Fix home TUI layout",
    updated_at: Date.now() - 3600_000,
    pinned: true,
    folder: "desktop",
  },
  {
    id: "s2",
    title: "Ship hermit-update",
    updated_at: Date.now() - 86400_000,
    folder: "desktop",
  },
];

const mockTranscripts = new Map<string, ChatItem[]>([
  [
    "s1",
    [
      { kind: "user", id: "u1", text: "右上角布局不对，帮我看看。", ts: Date.now() - 3600_000 },
      {
        kind: "thought",
        id: "t1",
        text: "Sidebar starts at row 0 while topbar only covers the main pane…",
        ts: Date.now() - 3590_000,
      },
      {
        kind: "tool",
        id: "tool1",
        name: "read_file",
        status: "ok",
        detail: "src/tui.c · draw_side / layout",
        output: "…layout code…",
        exit_code: 0,
        ts: Date.now() - 3580_000,
      },
      {
        kind: "assistant",
        id: "a1",
        text: "顶栏只盖主区、侧栏从第 0 行铺满，右上角会空出一块。已把 topbar 拉满并把 seat deck 对齐到顶栏下方。",
        ts: Date.now() - 3570_000,
      },
    ],
  ],
]);

let mockBusy = false;
let mockSettings: Settings = {
  provider: "deepseek",
  model: "deepseek-flash",
  approval: "auto",
  workspace: "~/hermit",
  plan_mode: false,
  api_key: "",
  reasoning_effort: "high",
  font_size: "m",
  language: "zh",
  native_titlebar: false,
};
let mockPending: AttachmentInfo[] = [];
let mockTodo = "";
let mockBash: BashRun[] = [];
const mockListeners = new Set<(e: EngineEvent) => void>();
let mockConsentResolve: ((n: number) => void) | null = null;
let mockQuestionResolve: ((s: string) => void) | null = null;

function emitMock(e: EngineEvent) {
  mockListeners.forEach((fn) => fn(e));
}

function normalizeSession(s: SessionInfo): SessionInfo {
  let updated_at = s.updated_at;
  if (updated_at > 0 && updated_at < 1e12) updated_at *= 1000;
  return { ...s, updated_at };
}

export async function listSessions(): Promise<SessionInfo[]> {
  const real = await tryInvoke<SessionInfo[]>("session_list");
  const list = real ?? mockSessions;
  return list.map(normalizeSession);
}

export async function newSession(): Promise<SessionInfo> {
  const real = await tryInvoke<SessionInfo>("session_new");
  if (real) return real;
  const s: SessionInfo = {
    id: `s${Date.now()}`,
    title: "New session",
    updated_at: Date.now(),
  };
  mockSessions.unshift(s);
  mockTranscripts.set(s.id, []);
  mockBash = [];
  return s;
}

export async function openSession(id: string): Promise<ChatItem[]> {
  const real = await tryInvoke<ChatItem[]>("session_open", { id });
  if (real) return real;
  return mockTranscripts.get(id) ?? [];
}

export async function renameSession(id: string, title: string): Promise<boolean> {
  const real = await tryInvoke<boolean>("session_rename", { id, title });
  if (real !== null) return real;
  const s = mockSessions.find((x) => x.id === id);
  if (!s) return false;
  s.title = title;
  s.updated_at = Date.now();
  return true;
}

export async function deleteSession(id: string): Promise<boolean> {
  const real = await tryInvoke<boolean>("session_delete", { id });
  if (real !== null) return real;
  const i = mockSessions.findIndex((x) => x.id === id);
  if (i < 0) return false;
  mockSessions.splice(i, 1);
  mockTranscripts.delete(id);
  return true;
}

export async function pinSession(id: string): Promise<boolean> {
  const real = await tryInvoke<boolean>("session_pin", { id });
  if (real !== null) return real;
  const s = mockSessions.find((x) => x.id === id);
  if (!s) return false;
  s.pinned = !s.pinned;
  mockSessions.sort((a, b) => Number(!!b.pinned) - Number(!!a.pinned));
  return true;
}

export async function setSessionFolder(
  id: string,
  folder: string | null,
): Promise<boolean> {
  const real = await tryInvoke<boolean>("session_set_folder", { id, folder });
  if (real !== null) return real;
  const s = mockSessions.find((x) => x.id === id);
  if (!s) return false;
  s.folder = folder;
  return true;
}

export async function getSettings(): Promise<Settings> {
  const real = await tryInvoke<Settings>("settings_get");
  return real ?? { ...mockSettings };
}

export async function setSettings(settings: Settings): Promise<Settings> {
  const real = await tryInvoke<Settings>("settings_set", { settings });
  if (real) {
    mockSettings = real;
    return real;
  }
  mockSettings = { ...settings };
  return mockSettings;
}

export async function pickWorkspace(): Promise<string | null> {
  try {
    const { open } = await import("@tauri-apps/plugin-dialog");
    const selected = await open({
      directory: true,
      multiple: false,
      title: "Choose workspace",
    });
    if (typeof selected === "string") return selected;
    return null;
  } catch {
    const next = window.prompt("Workspace path", mockSettings.workspace);
    return next && next.trim() ? next.trim() : null;
  }
}

export async function pickFiles(): Promise<string[]> {
  try {
    const { open } = await import("@tauri-apps/plugin-dialog");
    const selected = await open({
      multiple: true,
      title: "Attach files",
    });
    if (!selected) return [];
    return Array.isArray(selected) ? selected : [selected];
  } catch {
    return [];
  }
}

export async function listPending(): Promise<AttachmentInfo[]> {
  const real = await tryInvoke<AttachmentInfo[]>("attach_list");
  return real ?? mockPending;
}

export async function attachFile(path: string): Promise<AttachmentInfo | null> {
  const real = await tryInvoke<AttachmentInfo>("attach_file", { path });
  if (real) return real;
  const name = path.split(/[/\\]/).pop() || path;
  const info: AttachmentInfo = { id: `a${Date.now()}`, name, path };
  mockPending.push(info);
  return info;
}

export async function clearPending(): Promise<void> {
  await tryInvoke("attach_clear");
  mockPending = [];
}

export async function removePending(id: string): Promise<void> {
  await tryInvoke("attach_remove", { id });
  mockPending = mockPending.filter((a) => a.id !== id);
}

export async function listProviders(): Promise<ProviderInfo[]> {
  const real = await tryInvoke<ProviderInfo[]>("providers_list");
  return (
    real ?? [
      { name: "deepseek", model: "deepseek-flash", has_key: true, key_from: "env" },
      { name: "openai", model: "gpt-4.1", has_key: false },
      { name: "anthropic", model: "claude-sonnet-4", has_key: false },
    ]
  );
}

export async function useProvider(
  provider: string,
  model: string,
  key?: string,
): Promise<string> {
  const real = await tryInvoke<string>("providers_use", { provider, model, key: key ?? "" });
  if (real !== null) return real;
  mockSettings = { ...mockSettings, provider, model, api_key: key ?? mockSettings.api_key };
  return "";
}

export async function getUsage(): Promise<UsageInfo> {
  const real = await tryInvoke<UsageInfo>("usage_get");
  return real ?? { prompt: 0, out: 0, cost: 0, priced: false, pct: 0 };
}

export async function listWorkspaceFiles(query: string): Promise<string[]> {
  const real = await tryInvoke<string[]>("workspace_files", { query });
  if (real) return real;
  const sample = [
    "src/main.c",
    "src/tui.c",
    "apps/desktop/src/App.tsx",
    "README.md",
    "include/cst_agent.h",
  ];
  const q = query.toLowerCase();
  return sample.filter((p) => !q || p.toLowerCase().includes(q)).slice(0, 20);
}

export async function compactSession(): Promise<string> {
  const real = await tryInvoke<string>("session_compact");
  return real ?? "Compacted (mock).";
}

export async function exportSession(): Promise<string> {
  const real = await tryInvoke<string>("session_export");
  return real ?? "# Session export (mock)\n";
}

export async function engineStatus(): Promise<string> {
  return (await tryInvoke<string>("engine_status")) ?? "browser";
}

export async function getTodo(): Promise<string> {
  const real = await tryInvoke<string>("todo_get");
  if (real !== null) {
    mockTodo = real;
    return real;
  }
  return mockTodo;
}

export async function listBashRuns(): Promise<BashRun[]> {
  const real = await tryInvoke<BashRun[]>("bash_list");
  return real ?? mockBash;
}

export function isShellTool(name: string): boolean {
  const n = name.toLowerCase();
  return n.includes("shell") || n === "bash" || n === "sh" || n === "run_terminal";
}

/** Opt-in browser/host mock turns. Default: refuse so UI never silents as product. */
export function mockTurnsAllowed(): boolean {
  return (
    import.meta.env.VITE_HERMIT_ALLOW_MOCK === "1" ||
    (typeof localStorage !== "undefined" &&
      localStorage.getItem("hermit.allowMock") === "1")
  );
}

export async function sendTurn(text: string): Promise<void> {
  const real = await tryInvoke<void>("send_turn", { text });
  if (real !== null) return;

  if (!mockTurnsAllowed()) {
    emitMock({
      type: "error",
      message:
        "Engine unavailable (host/browser). Start with apps/desktop/run-dev.sh (needs libcstcore + DEEPSEEK_API_KEY or Settings key). Set hermit.allowMock=1 only for UI demos.",
    });
    return;
  }

  if (mockBusy) return;
  mockBusy = true;
  emitMock({ type: "status", message: "mock demo (not engine)" });
  emitMock({ type: "thought_delta", text: "Planning a short reply…" });
  await delay(300);
  const tid = `m${Date.now()}`;
  mockBash.push({
    id: tid,
    command: "hermit --version",
    status: "running",
    started_at: Date.now(),
  });
  emitMock({
    type: "tool_start",
    id: tid,
    name: "shell",
    detail: "hermit --version",
  });
  if (mockSettings.approval === "ask") {
    const id = `c${Date.now()}`;
    const ans = await new Promise<number>((resolve) => {
      mockConsentResolve = resolve;
      emitMock({
        type: "consent",
        req: {
          id,
          tool: "shell",
          detail: "hermit --version",
          preview: "$ hermit --version\n",
        },
      });
    });
    mockConsentResolve = null;
    if (ans === 0) {
      emitMock({
        type: "tool_end",
        id: tid,
        status: "denied",
        detail: "rejected",
      });
      const b = mockBash.find((x) => x.id === tid);
      if (b) {
        b.status = "denied";
        b.ended_at = Date.now();
      }
      emitMock({ type: "turn_end", ok: false });
      mockBusy = false;
      return;
    }
  }
  await delay(400);
  const b = mockBash.find((x) => x.id === tid);
  if (b) {
    b.status = "ok";
    b.output = "hermit 1.1.0\n";
    b.exit_code = 0;
    b.ended_at = Date.now();
  }
  emitMock({
    type: "tool_end",
    id: tid,
    status: "ok",
    detail: "hermit 1.1.0",
    output: "hermit 1.1.0\n",
    exit_code: 0,
  });
  mockTodo = "- [x] Inspect layout\n- [ ] Verify send path\n- [ ] Ship desktop polish";
  emitMock({ type: "todo", text: mockTodo });
  if (text.toLowerCase().includes("ask")) {
    const qid = `q${Date.now()}`;
    const answer = await new Promise<string>((resolve) => {
      mockQuestionResolve = resolve;
      emitMock({
        type: "question",
        req: {
          id: qid,
          question: "Which approach should we take?",
          options: ["Polish first", "Features first", "Skip"],
        },
      });
    });
    mockQuestionResolve = null;
    emitMock({ type: "status", message: `User answered: ${answer}` });
  }
  const reply =
    "[mock] UI demo only. Use run-dev.sh with engine + API key for real turns.";
  for (const ch of reply) {
    emitMock({ type: "assistant_delta", text: ch });
    await delay(8);
  }
  mockPending = [];
  emitMock({ type: "turn_end", ok: true });
  mockBusy = false;
}

export async function cancelTurn(): Promise<void> {
  await tryInvoke("cancel_turn");
  mockBusy = false;
  if (mockConsentResolve) {
    mockConsentResolve(0);
    mockConsentResolve = null;
  }
  if (mockQuestionResolve) {
    mockQuestionResolve("");
    mockQuestionResolve = null;
  }
  emitMock({ type: "turn_end", ok: false });
}

export async function answerConsent(
  id: string,
  answer: "deny" | "once" | "always_tool" | "always_prefix",
): Promise<void> {
  await tryInvoke("consent_answer", { id, answer });
  if (mockConsentResolve) {
    mockConsentResolve(answer === "deny" ? 0 : 1);
    mockConsentResolve = null;
  }
}

export async function answerQuestion(id: string, answer: string): Promise<void> {
  await tryInvoke("question_answer", { id, answer });
  if (mockQuestionResolve) {
    mockQuestionResolve(answer);
    mockQuestionResolve = null;
  }
}

export function getMockTodo(): string {
  return mockTodo;
}

export async function onEngineEvent(fn: (e: EngineEvent) => void): Promise<Unlisten> {
  try {
    const { listen } = await import("@tauri-apps/api/event");
    const un = await listen<EngineEvent>("hermit://event", (ev) => {
      if (ev.payload.type === "todo") mockTodo = ev.payload.text;
      fn(ev.payload);
    });
    return () => {
      un();
    };
  } catch {
    mockListeners.add(fn);
    return () => {
      mockListeners.delete(fn);
    };
  }
}

export async function onMenuEvent(fn: (id: string) => void): Promise<Unlisten> {
  try {
    const { listen } = await import("@tauri-apps/api/event");
    const un = await listen<string>("hermit://menu", (ev) => fn(ev.payload));
    return () => {
      un();
    };
  } catch {
    return () => undefined;
  }
}

function delay(ms: number) {
  return new Promise((r) => setTimeout(r, ms));
}
