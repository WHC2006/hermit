import { useCallback, useEffect, useState } from "react";
import { Rail } from "@/components/Rail";
import { Transcript } from "@/components/Transcript";
import { Composer } from "@/components/Composer";
import { ConsentModal } from "@/components/ConsentModal";
import {
  answerConsent,
  cancelTurn,
  getSettings,
  listSessions,
  newSession,
  onEngineEvent,
  openSession,
  sendTurn,
  type ChatItem,
  type ConsentRequest,
  type SessionInfo,
  type Settings,
} from "@/lib/bridge";
import "@/styles/app.css";

export default function App() {
  const [sessions, setSessions] = useState<SessionInfo[]>([]);
  const [activeId, setActiveId] = useState<string | null>(null);
  const [items, setItems] = useState<ChatItem[]>([]);
  const [draft, setDraft] = useState("");
  const [busy, setBusy] = useState(false);
  const [query, setQuery] = useState("");
  const [settings, setSettings] = useState<Settings>({
    provider: "deepseek",
    model: "deepseek-flash",
    approval: "auto",
    workspace: ".",
  });
  const [consent, setConsent] = useState<ConsentRequest | null>(null);
  const [showSettings, setShowSettings] = useState(false);

  const refreshSessions = useCallback(async () => {
    setSessions(await listSessions());
  }, []);

  useEffect(() => {
    void (async () => {
      setSettings(await getSettings());
      await refreshSessions();
    })();
  }, [refreshSessions]);

  useEffect(() => {
    let un: (() => void) | undefined;
    void onEngineEvent((ev) => {
      if (ev.type === "assistant_delta") {
        setItems((prev) => {
          const last = prev[prev.length - 1];
          if (last && last.kind === "assistant") {
            return [
              ...prev.slice(0, -1),
              { ...last, text: last.text + ev.text },
            ];
          }
          return [
            ...prev,
            { kind: "assistant", id: `a${Date.now()}`, text: ev.text },
          ];
        });
      } else if (ev.type === "thought_delta") {
        setItems((prev) => {
          const last = prev[prev.length - 1];
          if (last && last.kind === "thought") {
            return [
              ...prev.slice(0, -1),
              { ...last, text: last.text + "\n" + ev.text },
            ];
          }
          return [
            ...prev,
            { kind: "thought", id: `th${Date.now()}`, text: ev.text },
          ];
        });
      } else if (ev.type === "tool_start") {
        setItems((prev) => [
          ...prev,
          {
            kind: "tool",
            id: ev.id,
            name: ev.name,
            status: "running",
            detail: ev.detail,
          },
        ]);
      } else if (ev.type === "tool_end") {
        setItems((prev) =>
          prev.map((it) =>
            it.kind === "tool" && it.id === ev.id
              ? { ...it, status: ev.status, detail: ev.detail || it.detail }
              : it,
          ),
        );
      } else if (ev.type === "consent") {
        setConsent(ev.req);
      } else if (ev.type === "turn_end") {
        setBusy(false);
      } else if (ev.type === "error") {
        setBusy(false);
        setItems((prev) => [
          ...prev,
          {
            kind: "assistant",
            id: `err${Date.now()}`,
            text: `Error: ${ev.message}`,
          },
        ]);
      }
    }).then((u) => {
      un = u;
    });
    return () => un?.();
  }, []);

  const open = async (id: string) => {
    setActiveId(id);
    setItems(await openSession(id));
  };

  const onNew = async () => {
    const s = await newSession();
    await refreshSessions();
    setActiveId(s.id);
    setItems([]);
  };

  const onSend = async () => {
    const text = draft.trim();
    if (!text || busy) return;
    setDraft("");
    setBusy(true);
    setItems((prev) => [
      ...prev,
      { kind: "user", id: `u${Date.now()}`, text },
    ]);
    await sendTurn(text);
  };

  return (
    <div className="app">
      <Rail
        sessions={sessions}
        activeId={activeId}
        workspace={settings.workspace}
        query={query}
        onQuery={setQuery}
        onNew={() => void onNew()}
        onOpen={(id) => void open(id)}
        onSettings={() => setShowSettings(true)}
      />
      <section className="main">
        <header className="topbar">
          <h1>
            {sessions.find((s) => s.id === activeId)?.title ?? "New session"}
          </h1>
          <div className="chips">
            <span className="chip ok">engine ready</span>
            <span className="chip">
              <strong>{settings.model}</strong>
            </span>
          </div>
        </header>
        <Transcript items={items} />
        <Composer
          value={draft}
          busy={busy}
          settings={settings}
          onChange={setDraft}
          onSend={() => void onSend()}
          onStop={() => void cancelTurn()}
        />
      </section>
      {consent ? (
        <ConsentModal
          req={consent}
          onAnswer={(a) => {
            void answerConsent(consent.id, a);
            setConsent(null);
          }}
        />
      ) : null}
      {showSettings ? (
        <div className="consent" onClick={() => setShowSettings(false)}>
          <div
            className="consent-card"
            onClick={(e) => e.stopPropagation()}
          >
            <h3>Settings</h3>
            <pre>{JSON.stringify(settings, null, 2)}</pre>
            <div className="consent-actions">
              <button
                type="button"
                className="primary"
                onClick={() => setShowSettings(false)}
              >
                Close
              </button>
            </div>
          </div>
        </div>
      ) : null}
    </div>
  );
}
