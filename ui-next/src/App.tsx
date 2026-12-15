import {
  useCallback,
  useEffect,
  useMemo,
  useRef,
  useState,
  type CSSProperties,
} from "react";
import {
  AgentInterface,
  useThemeModePreference,
} from "@openuidev/react-ui";
import {
  HermitAssistantMessage,
  HermitToolCallTimelineNull,
  HermitUserMessage,
} from "./hermit/HermitAssistantMessage";
import { HermitSidebar } from "./hermit/HermitSidebar";
import { ThreadBridge } from "./hermit/ThreadBridge";
import { createHermitLLM } from "./hermit/llm";
import { createHermitStorage } from "./hermit/storage";
import { eventsUrl, hermitApi, type HermitState } from "./hermit/api";
import {
  SIDEBAR_DEFAULT,
  SIDEBAR_DRAWER_BREAKPOINT,
  computeRightbarWidth,
} from "./hermit/layout";

const starters = [
  {
    displayText: "仓库里有什么？",
    prompt: "看看这个仓库有什么，用几句话说明主要结构和用途",
  },
  {
    displayText: "跑一下自检",
    prompt: "帮我检查这个项目能不能构建，优先看 Makefile / CI",
  },
  {
    displayText: "解释 Plan/Build",
    prompt: "用 Hermit 的上下文解释 Plan 模式和 Build 模式分别适合什么任务",
  },
];

type PendingPerm = { id: number; tool?: string; detail?: string };

const THEME_KEY = "openui-theme-mode";
const RIGHT_KEY = "hermit-right-rail";

type StartCard = {
  id: string;
  title: string;
  desc: string;
  shortcut?: string;
  tone: "folder" | "term" | "web" | "ask" | "more";
  prompt?: string;
};

const startCards: StartCard[] = [
  {
    id: "files",
    title: "工作区文件",
    desc: "浏览当前会话工作区里的文件与改动",
    shortcut: "Ctrl P",
    tone: "folder",
    prompt: "列出工作区里的主要文件，并说明最近可能相关的改动",
  },
  {
    id: "term",
    title: "新建终端",
    desc: "在工作区里跑命令、看输出",
    shortcut: "Ctrl `",
    tone: "term",
    prompt: "在工作区跑一条安全的自检命令，并总结结果",
  },
  {
    id: "browse",
    title: "浏览器",
    desc: "打开网页或对照文档（需工具支持）",
    shortcut: "Ctrl T",
    tone: "web",
    prompt: "如果当前任务需要查文档，说明你会怎么查",
  },
  {
    id: "ask",
    title: "旁问",
    desc: "不打断主对话，就当前上下文追问",
    tone: "ask",
    prompt: "用旁问方式：根据当前会话，我还需要注意什么？",
  },
  {
    id: "more",
    title: "更多工具",
    desc: "Plan / Build、审批与模型座位都在顶栏与输入区",
    tone: "more",
  },
];

function fmtTok(n?: number): string {
  if (n == null || !Number.isFinite(n)) return "—";
  if (n >= 1e6) return `${(n / 1e6).toFixed(1)}M`;
  if (n >= 1e3) return `${(n / 1e3).toFixed(1)}k`;
  return String(Math.round(n));
}

function cacheHit(u?: HermitState["usage"]): string {
  if (!u) return "—";
  const hit = u.cached_tokens ?? 0;
  const miss = u.cache_miss_tokens ?? 0;
  const total = hit + miss;
  if (!total) return "—";
  return `${((hit / total) * 100).toFixed(1)}%`;
}

function wsTail(ws?: string): string {
  if (!ws) return "";
  const parts = ws.replace(/\\/g, "/").split("/");
  return parts.filter(Boolean).slice(-2).join("/") || ws;
}

export function App() {
  const llm = useMemo(() => createHermitLLM(), []);
  const storage = useMemo(() => createHermitStorage(), []);
  const { mode, setPreference } = useThemeModePreference();
  const [state, setState] = useState<HermitState | null>(null);
  const [needKey, setNeedKey] = useState(false);
  const [busyToggle, setBusyToggle] = useState(false);
  const [err, setErr] = useState("");
  const [perm, setPerm] = useState<PendingPerm | null>(null);
  const [activity, setActivity] = useState("");
  const [rightOpen, setRightOpen] = useState(() => {
    try {
      return localStorage.getItem(RIGHT_KEY) === "1";
    } catch {
      return false;
    }
  });
  const [rightTab, setRightTab] = useState<"start" | "changes" | "ctx" | "ask">(
    "start",
  );
  const [sideAskId, setSideAskId] = useState<string | null>(null);
  const [sideAskBusy, setSideAskBusy] = useState(false);
  const [sideAskInput, setSideAskInput] = useState("");
  const [sideAskStream, setSideAskStream] = useState("");
  const [sideAskErr, setSideAskErr] = useState("");
  const [sideAskNote, setSideAskNote] = useState("");
  const [sideAskHasAnswer, setSideAskHasAnswer] = useState(false);
  type SideAskMsg = { role: "user" | "assistant"; content: string };
  const [sideAskMsgs, setSideAskMsgs] = useState<SideAskMsg[]>([]);
  const sideAskThreadRef = useRef<HTMLDivElement | null>(null);
  const [viewTab, setViewTab] = useState<"chat" | "trace">("chat");
  const [rightW, setRightW] = useState(0);
  const [sessionId, setSessionId] = useState<string | null>(null);
  const [chatEpoch, setChatEpoch] = useState(0);
  const [sideOpen, setSideOpen] = useState(() => {
    if (typeof window === "undefined") return true;
    return window.innerWidth > SIDEBAR_DRAWER_BREAKPOINT;
  });
  const [vw, setVw] = useState(() =>
    typeof window !== "undefined" ? window.innerWidth : 1440,
  );
  const sideDrawer = vw <= SIDEBAR_DRAWER_BREAKPOINT;
  const sideWidth = sideOpen && !sideDrawer ? SIDEBAR_DEFAULT : 0;

  useEffect(() => {
    const calc = () => {
      const w = window.innerWidth;
      setVw(w);
      const drawer = w <= SIDEBAR_DRAWER_BREAKPOINT;
      setRightW(
        computeRightbarWidth(
          w,
          drawer || !sideOpen ? 0 : SIDEBAR_DEFAULT,
          rightOpen,
        ),
      );
    };
    calc();
    window.addEventListener("resize", calc);
    return () => window.removeEventListener("resize", calc);
  }, [rightOpen, sideOpen]);

  useEffect(() => {
    /* Entering drawer mode: close overlay so chat is usable. */
    if (sideDrawer) setSideOpen(false);
  }, [sideDrawer]);

  useEffect(() => {
    try {
      if (localStorage.getItem(THEME_KEY) == null) setPreference("dark");
      /* Prefer OpenUI sidebar collapsed; Hermit owns the wide session rail. */
      localStorage.setItem("openui-agent-sidebar-open", "false");
    } catch {
      setPreference("dark");
    }
  }, [setPreference]);

  useEffect(() => {
    try {
      localStorage.setItem(RIGHT_KEY, rightOpen ? "1" : "0");
    } catch {
      /* ignore */
    }
  }, [rightOpen]);

  const toggleTheme = () => {
    setPreference(mode === "dark" ? "light" : "dark");
  };

  const refresh = useCallback(async () => {
    try {
      const s = await hermitApi.state();
      setState(s);
      setErr("");
      if (s.session && !sessionId) setSessionId(s.session);
      const sa = s.side_ask;
      if (sa?.id) {
        setSideAskId(sa.id);
        setSideAskBusy(!!sa.busy);
        setSideAskHasAnswer(!!sa.has_answer);
      } else {
        setSideAskId(null);
        setSideAskBusy(false);
        setSideAskHasAnswer(false);
      }
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    }
  }, [sessionId]);

  useEffect(() => {
    void refresh();
    const t = setInterval(() => void refresh(), 4000);
    return () => clearInterval(t);
  }, [refresh]);

  /* Side-ask SSE: stream deltas into the right-rail transcript. */
  useEffect(() => {
    let es: EventSource | null = null;
    let dead = false;
    const open = () => {
      if (dead) return;
      es = new EventSource(eventsUrl());
      const onMsg = (ev: MessageEvent) => {
        let data: {
          type?: string;
          channel?: string;
          text?: string;
          answer?: string;
          error?: string;
          message?: string;
          reason?: string;
          id?: string;
        } | null = null;
        try {
          data = JSON.parse(String(ev.data || "{}"));
        } catch {
          return;
        }
        if (!data) return;
        const t = data.type || "";
        if (t === "side_ask_turn_begin") {
          setSideAskBusy(true);
          setSideAskStream("");
          setSideAskErr("");
          setSideAskNote("");
          setSideAskHasAnswer(false);
          if (data.id) setSideAskId(data.id);
          return;
        }
        if (t === "side_ask_delta" && typeof data.text === "string") {
          setSideAskStream((prev) => prev + data!.text);
          return;
        }
        if (t === "side_ask_turn_end") {
          setSideAskBusy(false);
          const ans =
            (typeof data.answer === "string" && data.answer) ||
            undefined;
          if (data.error) setSideAskErr(data.error);
          if (ans) {
            setSideAskMsgs((prev) => {
              const last = prev[prev.length - 1];
              if (last?.role === "assistant" && last.content === ans)
                return prev;
              return [...prev, { role: "assistant", content: ans }];
            });
            setSideAskHasAnswer(true);
          } else {
            setSideAskHasAnswer(false);
          }
          setSideAskStream("");
          void refresh();
          return;
        }
        if (t === "side_ask_discarded") {
          setSideAskId(null);
          setSideAskBusy(false);
          setSideAskHasAnswer(false);
          setSideAskStream("");
          setSideAskMsgs([]);
          setSideAskErr(
            data.reason === "main_turn"
              ? "主进程有新输入，旁问分支已丢弃"
              : data.reason
                ? `旁问已结束（${data.reason}）`
                : "旁问分支已丢弃",
          );
          return;
        }
      };
      for (const name of [
        "side_ask_turn_begin",
        "side_ask_delta",
        "side_ask_think_delta",
        "side_ask_tool",
        "side_ask_turn_end",
        "side_ask_discarded",
        "message",
      ]) {
        es.addEventListener(name, onMsg as EventListener);
      }
      es.onerror = () => {
        es?.close();
        es = null;
        if (!dead) setTimeout(open, 1500);
      };
    };
    open();
    return () => {
      dead = true;
      es?.close();
    };
  }, [refresh]);

  const loadSideAskDialogue = useCallback(async () => {
    try {
      const r = await hermitApi.sideAskMessages();
      const mapped = (r.messages || [])
        .filter(
          (m): m is { role: "user" | "assistant"; content: string } =>
            (m.role === "user" || m.role === "assistant") &&
            typeof m.content === "string" &&
            !!m.content.trim(),
        )
        .map((m) => ({ role: m.role, content: m.content }));
      setSideAskMsgs(mapped);
      if (r.id) setSideAskId(r.id);
      const lastAsst = [...mapped].reverse().find((m) => m.role === "assistant");
      setSideAskHasAnswer(!!lastAsst);
    } catch {
      /* ignore hydrate errors */
    }
  }, []);

  const ensureSideAsk = useCallback(async () => {
    if (sideAskId && !sideAskBusy) return sideAskId;
    if (sideAskBusy && sideAskId) return sideAskId;
    setSideAskErr("");
    setSideAskNote("");
    const r = await hermitApi.sideAskStart();
    const id = r.id || null;
    setSideAskId(id);
    setSideAskStream("");
    setSideAskHasAnswer(false);
    setSideAskMsgs([]);
    await refresh();
    return id;
  }, [refresh, sideAskBusy, sideAskId]);

  const runSideAsk = useCallback(async () => {
    const q = sideAskInput.trim();
    if (!q || sideAskBusy) return;
    setSideAskErr("");
    setSideAskNote("");
    try {
      await ensureSideAsk();
      setSideAskMsgs((prev) => [...prev, { role: "user", content: q }]);
      setSideAskInput("");
      setSideAskStream("");
      setSideAskBusy(true);
      await hermitApi.sideAskTurn(q);
    } catch (e) {
      setSideAskBusy(false);
      setSideAskErr(e instanceof Error ? e.message : String(e));
    }
  }, [ensureSideAsk, sideAskBusy, sideAskInput]);

  const injectSideAsk = useCallback(async () => {
    try {
      setSideAskErr("");
      setSideAskNote("");
      const lastAsst = [...sideAskMsgs]
        .reverse()
        .find((m) => m.role === "assistant");
      const text =
        sideAskStream.trim() ||
        lastAsst?.content.trim() ||
        undefined;
      await hermitApi.sideAskInject(text);
      setSideAskNote("已注入主会话思考链（note）");
      await refresh();
      /* Reload OpenUI thread so the inject user-note appears in the main chat. */
      setChatEpoch((n) => n + 1);
    } catch (e) {
      setSideAskNote("");
      setSideAskErr(e instanceof Error ? e.message : String(e));
    }
  }, [refresh, sideAskMsgs, sideAskStream]);

  useEffect(() => {
    if (rightTab !== "ask" || !rightOpen) return;
    void (async () => {
      try {
        const st = await hermitApi.state();
        if (st.side_ask?.id) {
          setSideAskId(st.side_ask.id);
          setSideAskBusy(!!st.side_ask.busy);
          setSideAskHasAnswer(!!st.side_ask.has_answer);
          await loadSideAskDialogue();
          return;
        }
        await ensureSideAsk();
      } catch (e) {
        setSideAskErr(e instanceof Error ? e.message : String(e));
      }
    })();
  }, [rightTab, rightOpen, ensureSideAsk, loadSideAskDialogue]);

  useEffect(() => {
    const el = sideAskThreadRef.current;
    if (!el) return;
    el.scrollTop = el.scrollHeight;
  }, [sideAskMsgs, sideAskStream, sideAskBusy]);

  const selectSession = async (id: string) => {
    if (id === sessionId) return;
    try {
      await hermitApi.switchSession(id);
      setSessionId(id);
      setChatEpoch((n) => n + 1);
      await refresh();
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    }
  };

  const newSession = async () => {
    try {
      const r = await hermitApi.newSession();
      const id = r.session || (await hermitApi.state()).session || null;
      setSessionId(id);
      setChatEpoch((n) => n + 1);
      await refresh();
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    }
  };

  useEffect(() => {
    const onNeedKey = () => setNeedKey(true);
    const onPerm = (e: Event) => {
      const d = (e as CustomEvent<PendingPerm>).detail;
      if (d && typeof d.id === "number") setPerm(d);
    };
    const onAct = (e: Event) => {
      const d = (e as CustomEvent<string>).detail;
      if (typeof d === "string") setActivity(d);
    };
    window.addEventListener("hermit-need-key", onNeedKey);
    window.addEventListener("hermit-permission", onPerm as EventListener);
    window.addEventListener("hermit-activity", onAct as EventListener);
    return () => {
      window.removeEventListener("hermit-need-key", onNeedKey);
      window.removeEventListener("hermit-permission", onPerm as EventListener);
      window.removeEventListener("hermit-activity", onAct as EventListener);
    };
  }, []);

  const planMode = !!state?.plan_mode;
  const busy = !!(state?.status_busy || state?.busy);
  const usage = state?.turn_usage ?? state?.usage;
  const ctxUsed = state?.context_tokens;
  const ctxMax = state?.model_info?.context;
  const ctxPct =
    ctxUsed != null && ctxMax
      ? Math.min(100, Math.round((ctxUsed / ctxMax) * 100))
      : null;

  const setPlan = async (want: boolean) => {
    if (busyToggle || want === planMode) return;
    setBusyToggle(true);
    try {
      await hermitApi.config({ plan_mode: want });
      await refresh();
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    } finally {
      setBusyToggle(false);
    }
  };

  const answerPerm = async (answer: string) => {
    if (!perm) return;
    try {
      await hermitApi.permission(perm.id, answer);
      setPerm(null);
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    }
  };

  const fillComposer = (text: string) => {
    const el =
      document.querySelector<HTMLTextAreaElement>(
        ".openui-agent-thread-composer__input, .openui-agent-desktop-welcome-composer__input, textarea",
      ) || null;
    if (!el) return;
    const proto = Object.getOwnPropertyDescriptor(
      HTMLTextAreaElement.prototype,
      "value",
    );
    proto?.set?.call(el, text);
    el.dispatchEvent(new Event("input", { bubbles: true }));
    el.focus();
  };

  /* Composer placeholder — single clear line (avoid narrow-textarea wrap/叠字). */
  useEffect(() => {
    const PH = "发消息或创建任务，/ 调用命令，@ 文件或对话";
    const apply = () => {
      document
        .querySelectorAll<HTMLTextAreaElement>(
          ".openui-agent-thread-composer__input, .openui-agent-desktop-welcome-composer__input",
        )
        .forEach((el) => {
          if (el.placeholder !== PH) el.placeholder = PH;
          /* cols=20 makes the field ~172px wide → placeholder wraps mid-phrase */
          if (el.cols !== 1) el.cols = 1;
        });
    };
    apply();
    const t = setInterval(apply, 1200);
    return () => clearInterval(t);
  }, [chatEpoch, sessionId]);

  return (
    <div
      className={`hermit-shell${rightOpen && rightW > 0 ? " has-right" : ""}${sideOpen ? " side-open" : " side-closed"}${sideDrawer ? " side-drawer" : ""}`}
      data-theme={mode}
      style={
        {
          ["--h-sidebar-w"]: `${SIDEBAR_DEFAULT}px`,
          ["--h-sidebar-track"]: `${sideWidth}px`,
          ["--h-right-w"]: `${rightW}px`,
        } as CSSProperties
      }
    >
      <div className="hermit-frame">
      {sideOpen ? (
        <HermitSidebar
          currentId={sessionId}
          connected={!err && !!state}
          onSelect={(id) => {
            void selectSession(id);
            if (sideDrawer) setSideOpen(false);
          }}
          onNew={() => {
            void newSession();
            if (sideDrawer) setSideOpen(false);
          }}
          onToggle={() => setSideOpen(false)}
          width={SIDEBAR_DEFAULT}
          drawer={sideDrawer}
        />
      ) : null}
      {sideDrawer && sideOpen ? (
        <button
          type="button"
          className="hermit-scrim"
          aria-label="关闭侧栏"
          onClick={() => setSideOpen(false)}
        />
      ) : null}
      <div className="hermit-center">
      <header className="hermit-chrome">
        <div className="hermit-chrome__left">
          <button
            type="button"
            className="theme-toggle hermit-side-toggle"
            aria-label={sideOpen ? "收起侧栏" : "打开侧栏"}
            aria-pressed={sideOpen}
            title="侧栏"
            onClick={() => setSideOpen((v) => !v)}
          >
            <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.8" aria-hidden>
              <rect x="3" y="4" width="18" height="16" rx="2" />
              <path d="M9 4v16" />
            </svg>
          </button>
          <nav className="hermit-views" aria-label="视图">
            <button
              type="button"
              className={viewTab === "chat" ? "is-on" : ""}
              aria-pressed={viewTab === "chat"}
              onClick={() => setViewTab("chat")}
            >
              对话
            </button>
            <button
              type="button"
              className={viewTab === "trace" ? "is-on" : ""}
              aria-pressed={viewTab === "trace"}
              onClick={() => {
                setViewTab("trace");
                setRightOpen(true);
                setRightTab("ctx");
              }}
            >
              轨迹
            </button>
          </nav>
          <div className="plan-build" role="group" aria-label="Plan or Build">
            <button
              type="button"
              aria-pressed={planMode ? "true" : "false"}
              disabled={busyToggle}
              onClick={() => void setPlan(true)}
            >
              Plan
            </button>
            <button
              type="button"
              aria-pressed={!planMode ? "true" : "false"}
              disabled={busyToggle}
              onClick={() => void setPlan(false)}
            >
              Build
            </button>
          </div>
          <span className="hermit-chip">{state?.mode || "coding"}</span>
          <span className="hermit-chip hermit-chip--model">
            {[state?.provider, state?.model].filter(Boolean).join(" · ") || "…"}
          </span>
          {busy ? (
            <span className="hermit-pill hermit-pill--run">运行中</span>
          ) : null}
          {activity ? <span className="activity">{activity}</span> : null}
        </div>
        <div className="hermit-chrome__right">
          {state?.workspace ? (
            <span className="hermit-path" title={state.workspace}>
              {wsTail(state.workspace)}
            </span>
          ) : null}
          <a className="hermit-link" href="/" title="经典壳">
            经典壳
          </a>
          <button
            type="button"
            className="theme-toggle"
            aria-label={mode === "dark" ? "切换到浅色模式" : "切换到深色模式"}
            title={mode === "dark" ? "浅色" : "深色"}
            onClick={toggleTheme}
          >
            {mode === "dark" ? (
              <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.8" aria-hidden>
                <circle cx="12" cy="12" r="4" />
                <path d="M12 2v2M12 20v2M4.9 4.9l1.4 1.4M17.7 17.7l1.4 1.4M2 12h2M20 12h2M4.9 19.1l1.4-1.4M17.7 6.3l1.4-1.4" />
              </svg>
            ) : (
              <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.8" aria-hidden>
                <path d="M21 14.5A8.5 8.5 0 1 1 9.5 3a7 7 0 0 0 11.5 11.5z" />
              </svg>
            )}
          </button>
          <button
            type="button"
            className={`theme-toggle${rightOpen ? " is-on" : ""}`}
            aria-pressed={rightOpen}
            aria-label={rightOpen ? "收起右辅栏" : "打开右辅栏"}
            title="右辅栏"
            onClick={() => setRightOpen((v) => !v)}
          >
            <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.8" aria-hidden>
              <rect x="3" y="4" width="18" height="16" rx="2" />
              <path d="M15 4v16" />
            </svg>
          </button>
        </div>
      </header>

      {(needKey || err) && (
        <div className="need-key" role="status">
          {needKey
            ? "引擎回报 need_key：请先配置提供商与 API key（例如 deepseek），再发消息。"
            : err}
        </div>
      )}

      {perm && (
        <div className="perm-bar" role="alertdialog" aria-label="工具审批">
          <span>
            审批 <code>{perm.tool || "tool"}</code>
            {perm.detail ? ` — ${perm.detail.slice(0, 160)}` : ""}
          </span>
          <button type="button" onClick={() => void answerPerm("allow once")}>
            允许一次
          </button>
          <button type="button" onClick={() => void answerPerm("allow")}>
            允许
          </button>
          <button type="button" onClick={() => void answerPerm("deny")}>
            拒绝
          </button>
        </div>
      )}

      <div className="hermit-main">
        <div className="chat-host">
          <AgentInterface
            key={`${sessionId || "none"}-${chatEpoch}`}
            llm={llm}
            storage={storage}
            agentName="Hermit"
            theme={{ mode }}
            starters={starters}
            starterVariant="short"
            scrollVariant="always"
            components={{
              AssistantMessage: HermitAssistantMessage,
              UserMessage: HermitUserMessage,
              ToolCallTimeline: HermitToolCallTimelineNull,
            }}
          >
            <ThreadBridge sessionId={sessionId} />
            <AgentInterface.Welcome
              title="Hermit"
              description="选工具卡开始，或直接在下方输入。"
              starterVariant="short"
            />
          </AgentInterface>
          {/* Shown only while OpenUI welcome is mounted (:has). */}
          <div className="hermit-welcome-tools">
            <div className="hermit-start">
              <div className="hermit-start__bar">
                <span className="hermit-start__label">开始</span>
              </div>
                <ul className="hermit-start__cards">
                {startCards.map((c) => (
                  <li key={c.id}>
                    <button
                      type="button"
                      className={`hermit-start__card tone-${c.tone}`}
                      disabled={c.id !== "ask" && !c.prompt}
                      onClick={() => {
                        if (c.id === "ask") {
                          setRightOpen(true);
                          setRightTab("ask");
                          return;
                        }
                        if (c.prompt) fillComposer(c.prompt);
                      }}
                    >
                      <span className="hermit-start__ico" aria-hidden />
                      <span className="hermit-start__text">
                        <span className="hermit-start__title">{c.title}</span>
                        <span className="hermit-start__desc">{c.desc}</span>
                      </span>
                      {c.shortcut ? (
                        <kbd className="hermit-start__kbd">{c.shortcut}</kbd>
                      ) : null}
                    </button>
                  </li>
                ))}
              </ul>
            </div>
          </div>
        </div>

        {rightOpen && rightW > 0 ? (
          <aside className="hermit-right" aria-label="右辅栏">
            <div className="hermit-right__tabs" role="tablist">
              {(
                [
                  ["start", "开始"],
                  ["changes", "改动"],
                  ["ctx", "上下文"],
                  ["ask", "旁问"],
                ] as const
              ).map(([id, label]) => (
                <button
                  key={id}
                  type="button"
                  role="tab"
                  aria-selected={rightTab === id}
                  className={rightTab === id ? "is-on" : ""}
                  onClick={() => setRightTab(id)}
                >
                  {label}
                </button>
              ))}
            </div>
            <div className="hermit-right__body">
              {rightTab === "start" ? (
                <ul className="hermit-start__cards hermit-start__cards--rail">
                  {startCards.map((c) => (
                    <li key={c.id}>
                      <button
                        type="button"
                        className={`hermit-start__card tone-${c.tone}`}
                        disabled={c.id !== "ask" && !c.prompt}
                        onClick={() => {
                          if (c.id === "ask") {
                            setRightTab("ask");
                            return;
                          }
                          if (c.prompt) fillComposer(c.prompt);
                        }}
                      >
                        <span className="hermit-start__ico" aria-hidden />
                        <span className="hermit-start__text">
                          <span className="hermit-start__title">{c.title}</span>
                          <span className="hermit-start__desc">{c.desc}</span>
                        </span>
                        {c.shortcut ? (
                          <kbd className="hermit-start__kbd">{c.shortcut}</kbd>
                        ) : null}
                      </button>
                    </li>
                  ))}
                </ul>
              ) : null}
              {rightTab === "changes" ? (
                <div className="hermit-right__panel">
                  <p className="hermit-right__empty">
                    本轮文件改动会在对话里以「已编辑」条出现。完整 diff 走经典壳
                    / 工作区。
                  </p>
                  <button
                    type="button"
                    className="hermit-right__action"
                    onClick={() =>
                      fillComposer(
                        "总结本会话里你改过的文件，列出路径与大致改动",
                      )
                    }
                  >
                    汇总本轮改动
                  </button>
                </div>
              ) : null}
              {rightTab === "ctx" ? (
                <div className="hermit-ctx">
                  <div className="hermit-ctx__row">
                    <span>上下文</span>
                    <span>
                      {fmtTok(ctxUsed)}
                      {ctxMax ? ` / ${fmtTok(ctxMax)}` : ""}
                      {ctxPct != null ? ` · ${ctxPct}%` : ""}
                    </span>
                  </div>
                  <div
                    className="hermit-ctx__bar"
                    role="progressbar"
                    aria-valuenow={ctxPct ?? 0}
                    aria-valuemin={0}
                    aria-valuemax={100}
                  >
                    <i style={{ width: `${ctxPct ?? 0}%` }} />
                  </div>
                  <div className="hermit-ctx__row">
                    <span>会话</span>
                    <span className="hermit-ctx__mono">
                      {(sessionId || state?.session || "—").slice(0, 8)}
                    </span>
                  </div>
                  <div className="hermit-ctx__row">
                    <span>审批</span>
                    <span>{state?.approval || "—"}</span>
                  </div>
                  <div className="hermit-ctx__row">
                    <span>Todo</span>
                    <span className="hermit-ctx__todo">
                      {state?.todo?.trim() || "没有进行中的任务"}
                    </span>
                  </div>
                </div>
              ) : null}
              {rightTab === "ask" ? (
                <div className="hermit-right__panel hermit-side-ask hermit-side-ask--chat">
                  <div className="hermit-side-ask__head">
                    <p className="hermit-right__empty">
                      只读多轮旁问：同一分支内可连续追问；主输入会丢弃本分支。
                    </p>
                    {sideAskId ? (
                      <div className="hermit-side-ask__meta">
                        分支 <code>{sideAskId}</code>
                        {sideAskBusy ? " · 运行中" : ""}
                        {sideAskMsgs.length
                          ? ` · ${sideAskMsgs.length} 条`
                          : ""}
                      </div>
                    ) : null}
                  </div>
                  <div
                    className="hermit-side-ask__thread"
                    ref={sideAskThreadRef}
                  >
                    {sideAskMsgs.length === 0 && !sideAskStream && !sideAskBusy ? (
                      <p className="hermit-right__empty">
                        在下方提问，开始与旁问分支的多轮对话。
                      </p>
                    ) : null}
                    {sideAskMsgs.map((m, i) => (
                      <div
                        key={`${m.role}-${i}-${m.content.slice(0, 12)}`}
                        className={`hermit-side-ask__bubble hermit-side-ask__bubble--${m.role}`}
                      >
                        <div className="hermit-side-ask__bubble-role">
                          {m.role === "user" ? "你" : "旁问"}
                        </div>
                        <pre className="hermit-side-ask__bubble-body">
                          {m.content}
                        </pre>
                      </div>
                    ))}
                    {sideAskBusy || sideAskStream ? (
                      <div className="hermit-side-ask__bubble hermit-side-ask__bubble--assistant hermit-side-ask__bubble--live">
                        <div className="hermit-side-ask__bubble-role">旁问</div>
                        <pre className="hermit-side-ask__bubble-body">
                          {sideAskStream || "…"}
                        </pre>
                      </div>
                    ) : null}
                  </div>
                  {sideAskErr ? (
                    <p className="hermit-side-ask__err">{sideAskErr}</p>
                  ) : null}
                  {sideAskNote ? (
                    <p className="hermit-side-ask__ok">{sideAskNote}</p>
                  ) : null}
                  <div className="hermit-side-ask__composer">
                    <textarea
                      className="hermit-side-ask__input"
                      rows={2}
                      value={sideAskInput}
                      disabled={sideAskBusy}
                      onChange={(e) => setSideAskInput(e.target.value)}
                      onKeyDown={(e) => {
                        if (e.key === "Enter" && !e.shiftKey) {
                          e.preventDefault();
                          void runSideAsk();
                        }
                      }}
                      placeholder="继续追问…（Enter 发送，Shift+Enter 换行）"
                    />
                    <div className="hermit-side-ask__actions">
                      <button
                        type="button"
                        className="hermit-right__action"
                        disabled={sideAskBusy || !sideAskInput.trim()}
                        onClick={() => void runSideAsk()}
                      >
                        {sideAskBusy ? "旁问中…" : "发送"}
                      </button>
                      <button
                        type="button"
                        className="hermit-right__action hermit-right__action--ghost"
                        disabled={
                          sideAskBusy ||
                          (!sideAskHasAnswer &&
                            !sideAskStream.trim() &&
                            !sideAskMsgs.some((m) => m.role === "assistant"))
                        }
                        onClick={() => void injectSideAsk()}
                      >
                        注入主链
                      </button>
                    </div>
                  </div>
                </div>
              ) : null}
            </div>
          </aside>
        ) : null}
      </div>
      </div>
      </div>

      <footer className="hermit-telemetry" aria-label="遥测">
        <span className={`hermit-telemetry__dot${busy ? " is-busy" : ""}`} />
        <span>{busy ? "运行中" : "就绪"}</span>
        <span className="hermit-telemetry__sep" />
        <span title="本轮/累计请求">
          {usage?.requests != null ? `${usage.requests} 请求` : "—"}
        </span>
        <span>
          prompt {fmtTok(usage?.prompt_tokens)} · out{" "}
          {fmtTok(usage?.completion_tokens)}
        </span>
        <span>缓存 {cacheHit(usage)}</span>
        <span>
          ctx {fmtTok(ctxUsed)}
          {ctxPct != null ? ` · ${ctxPct}%` : ""}
        </span>
        {usage?.priced && usage.cost != null ? (
          <span>
            {usage.currency === "CNY" || !usage.currency ? "¥" : ""}
            {Number(usage.cost).toFixed(2)}
          </span>
        ) : null}
        <span className="hermit-telemetry__grow" />
        <span>{state?.approval || "auto"}</span>
        <span>{state?.mode || "coding"}</span>
        {state?.version ? <span>v{state.version}</span> : null}
      </footer>
    </div>
  );
}
