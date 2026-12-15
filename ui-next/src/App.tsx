import { useCallback, useEffect, useMemo, useState } from "react";
import { AgentInterface } from "@openuidev/react-ui";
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

export function App() {
  const llm = useMemo(() => createHermitLLM(), []);
  const storage = useMemo(() => createHermitStorage(), []);
  const [state, setState] = useState<HermitState | null>(null);
  const [needKey, setNeedKey] = useState(false);
  const [busyToggle, setBusyToggle] = useState(false);
  const [err, setErr] = useState("");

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
    window.addEventListener("hermit-need-key", onNeedKey);
    return () => window.removeEventListener("hermit-need-key", onNeedKey);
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

  return (
    <div className="hermit-shell">
      <header className="hermit-chrome">
        <strong>Hermit · UI Next</strong>
        <span className="muted">OpenUI AgentInterface + cst-webui/1</span>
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
        <span className="spacer" />
        <a href="/">经典壳</a>
        <a href="/oui">OUI iframe</a>
        <a
          href="https://github.com/thesysdev/open-intelligent-ui"
          target="_blank"
          rel="noopener noreferrer"
        >
          OpenUI 上游
        </a>
      </header>

      {(needKey || err) && (
        <div className="need-key" role="status">
          {needKey
            ? "引擎回报 need_key：请先在经典壳 / 里配置提供商与 API key，再回到本页发消息。"
            : err}{" "}
          {needKey && <a href="/">打开 /</a>}
        </div>
      )}

      <div className="chat-host">
        <AgentInterface
          llm={llm}
          storage={storage}
          agentName="Hermit"
          theme={{ mode: "light" }}
          starters={starters}
          starterVariant="card"
          scrollVariant="always"
        >
          <AgentInterface.ThreadHeader showChatTitle />
          <AgentInterface.Welcome
            title="Hermit + OpenUI"
            description="这是基于 open-intelligent-ui 壳改造的预览：消息走 Hermit 真实 /api/turn 与 SSE，不是官方 demo 的 iframe。"
            starterVariant="card"
          />
        </AgentInterface>
      </div>
    </div>
  );
}
