import { useCallback, useEffect, useMemo, useState } from "react";
import {
  AgentInterface,
  useThemeModePreference,
} from "@openuidev/react-ui";
import {
  HermitAssistantMessage,
  HermitToolCallTimelineNull,
} from "./hermit/HermitAssistantMessage";
import { createHermitLLM } from "./hermit/llm";
import { createHermitStorage } from "./hermit/storage";
import { hermitApi, type HermitState } from "./hermit/api";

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

  const toggleTheme = () => {
    setPreference(mode === "dark" ? "light" : "dark");
  };

  const refresh = useCallback(async () => {
    try {
      const s = await hermitApi.state();
      setState(s);
      setErr("");
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    }
  }, []);

  useEffect(() => {
    void refresh();
    const t = setInterval(() => void refresh(), 4000);
    return () => clearInterval(t);
  }, [refresh]);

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

  return (
    <div className="hermit-shell" data-theme={mode}>
      <header className="hermit-chrome">
        <strong>Hermit</strong>
        <span className="muted">UI Next · 编码代理</span>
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
        <span className="muted">
          {[state?.provider, state?.model, state?.mode, state?.busy ? "busy" : "idle"]
            .filter(Boolean)
            .join(" · ")}
        </span>
        {activity ? <span className="activity">{activity}</span> : null}
        <span className="spacer" />
        <a href="/">经典壳</a>
        <button
          type="button"
          className="theme-toggle"
          aria-label={mode === "dark" ? "切换到浅色模式" : "切换到深色模式"}
          title={mode === "dark" ? "浅色" : "深色"}
          onClick={toggleTheme}
        >
          {mode === "dark" ? "浅色" : "深色"}
        </button>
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

      <div className="chat-host">
        <AgentInterface
          llm={llm}
          storage={storage}
          agentName="Hermit"
          theme={{ mode }}
          starters={starters}
          starterVariant="card"
          scrollVariant="always"
          components={{
            AssistantMessage: HermitAssistantMessage,
            ToolCallTimeline: HermitToolCallTimelineNull,
          }}
        >
          <AgentInterface.ThreadHeader showChatTitle />
          <AgentInterface.Welcome
            title="Hermit"
            description="单进程编码代理。对话走本机 cst-webui/1（/api/turn · SSE）。"
            starterVariant="card"
          />
        </AgentInterface>
      </div>
    </div>
  );
}
