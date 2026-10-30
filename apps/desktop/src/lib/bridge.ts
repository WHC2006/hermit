/** IPC / mock bridge for Hermit desktop. */

export type SessionInfo = {
  id: string;
  title: string;
  updated_at: number;
};

export type ConsentRequest = {
  id: string;
  tool: string;
  detail: string;
};

export type ChatItem =
  | { kind: "user"; id: string; text: string }
  | { kind: "assistant"; id: string; text: string }
  | { kind: "thought"; id: string; text: string }
  | {
      kind: "tool";
      id: string;
      name: string;
      status: "running" | "ok" | "denied" | "error";
      detail: string;
    };

export type EngineEvent =
  | { type: "assistant_delta"; text: string }
  | { type: "thought_delta"; text: string }
  | { type: "tool_start"; id: string; name: string; detail: string }
  | { type: "tool_end"; id: string; status: "ok" | "denied" | "error"; detail: string }
  | { type: "consent"; req: ConsentRequest }
  | { type: "turn_end"; ok: boolean }
  | { type: "error"; message: string };

export type Settings = {
  provider: string;
  model: string;
  approval: "ask" | "auto" | "yolo";
  workspace: string;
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
  },
  {
    id: "s2",
    title: "Ship hermit-update",
    updated_at: Date.now() - 86400_000,
  },
];

let mockBusy = false;
const mockListeners = new Set<(e: EngineEvent) => void>();

function emitMock(e: EngineEvent) {
  mockListeners.forEach((fn) => fn(e));
}

export async function listSessions(): Promise<SessionInfo[]> {
  const real = await tryInvoke<SessionInfo[]>("session_list");
  return real ?? mockSessions;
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
  return s;
}

export async function openSession(id: string): Promise<ChatItem[]> {
  const real = await tryInvoke<ChatItem[]>("session_open", { id });
  if (real) return real;
  if (id === "s1") {
    return [
      { kind: "user", id: "u1", text: "右上角布局不对，帮我看看。" },
      {
        kind: "thought",
        id: "t1",
        text: "Sidebar starts at row 0 while topbar only covers the main pane…",
      },
      {
        kind: "tool",
        id: "tool1",
        name: "read_file",
        status: "ok",
        detail: "src/tui.c · draw_side / layout",
      },
      {
        kind: "assistant",
        id: "a1",
        text: "顶栏只盖主区、侧栏从第 0 行铺满，右上角会空出一块。已把 topbar 拉满并把 seat deck 对齐到顶栏下方。",
      },
    ];
  }
  return [];
}

export async function getSettings(): Promise<Settings> {
  const real = await tryInvoke<Settings>("settings_get");
  return (
    real ?? {
      provider: "deepseek",
      model: "deepseek-flash",
      approval: "auto",
      workspace: "~/hermit",
    }
  );
}

export async function sendTurn(text: string): Promise<void> {
  const real = await tryInvoke<void>("send_turn", { text });
  if (real !== null) return;
  if (mockBusy) return;
  mockBusy = true;
  emitMock({ type: "thought_delta", text: "Planning a short reply…" });
  await delay(400);
  emitMock({
    type: "tool_start",
    id: "m1",
    name: "shell",
    detail: "hermit --version",
  });
  await delay(500);
  emitMock({
    type: "tool_end",
    id: "m1",
    status: "ok",
    detail: "hermit 1.1.0",
  });
  const reply =
    "这是桌面壳的本地演示流（未链上引擎时）。接上 libcstcore 后，这里会变成真实 turn。";
  for (const ch of reply) {
    emitMock({ type: "assistant_delta", text: ch });
    await delay(12);
  }
  emitMock({ type: "turn_end", ok: true });
  mockBusy = false;
}

export async function cancelTurn(): Promise<void> {
  await tryInvoke("cancel_turn");
  mockBusy = false;
  emitMock({ type: "turn_end", ok: false });
}

export async function answerConsent(
  id: string,
  answer: "deny" | "once" | "always_tool" | "always_prefix",
): Promise<void> {
  await tryInvoke("consent_answer", { id, answer });
}

export async function onEngineEvent(fn: (e: EngineEvent) => void): Promise<Unlisten> {
  try {
    const { listen } = await import("@tauri-apps/api/event");
    const un = await listen<EngineEvent>("hermit://event", (ev) => fn(ev.payload));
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

function delay(ms: number) {
  return new Promise((r) => setTimeout(r, ms));
}
