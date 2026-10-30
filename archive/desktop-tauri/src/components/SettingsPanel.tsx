import { useState } from "react";
import type { ProviderInfo, Settings } from "@/lib/bridge";

type Tab = "general" | "model" | "agent" | "workspace" | "about";

type Props = {
  settings: Settings;
  providers: ProviderInfo[];
  engine: string;
  onSave: (s: Settings) => void;
  onUseProvider: (provider: string, model: string, key?: string) => void;
  onClose: () => void;
};

export function SettingsPanel({
  settings,
  providers,
  engine,
  onSave,
  onUseProvider,
  onClose,
}: Props) {
  const [tab, setTab] = useState<Tab>("general");
  const [draft, setDraft] = useState<Settings>({
    reasoning_effort: "high",
    font_size: "m",
    language: "zh",
    native_titlebar: false,
    ...settings,
  });

  const tabs: { id: Tab; label: string }[] = [
    { id: "general", label: "通用" },
    { id: "model", label: "模型" },
    { id: "agent", label: "智能体" },
    { id: "workspace", label: "工作区" },
    { id: "about", label: "关于" },
  ];

  return (
    <div className="settings-scrim" onClick={onClose}>
      <div
        className="settings-card"
        style={{ width: "min(720px, calc(100% - 48px))", display: "flex", gap: 16 }}
        onClick={(e) => e.stopPropagation()}
      >
        <div className="settings-nav">
          <h3>设置</h3>
          {tabs.map((t) => (
            <button
              key={t.id}
              type="button"
              className={tab === t.id ? "active" : ""}
              onClick={() => setTab(t.id)}
            >
              {t.label}
            </button>
          ))}
        </div>
        <div className="settings-body">
          {tab === "general" ? (
            <>
              <label className="field">
                <span>字号</span>
                <div className="seg">
                  {(["s", "m", "l", "xl"] as const).map((f) => (
                    <button
                      key={f}
                      type="button"
                      className={draft.font_size === f ? "active" : ""}
                      onClick={() => setDraft({ ...draft, font_size: f })}
                    >
                      {f.toUpperCase()}
                    </button>
                  ))}
                </div>
              </label>
              <label className="field">
                <span>语言</span>
                <div className="seg">
                  <button
                    type="button"
                    className={draft.language === "zh" ? "active" : ""}
                    onClick={() => setDraft({ ...draft, language: "zh" })}
                  >
                    简体中文
                  </button>
                  <button
                    type="button"
                    className={draft.language === "en" ? "active" : ""}
                    onClick={() => setDraft({ ...draft, language: "en" })}
                  >
                    English
                  </button>
                </div>
              </label>
              <label className="field field-row">
                <span>使用系统标题栏</span>
                <input
                  type="checkbox"
                  checked={!!draft.native_titlebar}
                  onChange={(e) =>
                    setDraft({ ...draft, native_titlebar: e.target.checked })
                  }
                />
              </label>
            </>
          ) : null}

          {tab === "model" ? (
            <>
              <label className="field">
                <span>Provider</span>
                <select
                  value={draft.provider}
                  onChange={(e) => setDraft({ ...draft, provider: e.target.value })}
                >
                  {providers.map((p) => (
                    <option key={p.name} value={p.name}>
                      {p.name}
                      {p.has_key ? "" : " (no key)"}
                    </option>
                  ))}
                  {!providers.find((p) => p.name === draft.provider) ? (
                    <option value={draft.provider}>{draft.provider}</option>
                  ) : null}
                </select>
              </label>
              <label className="field">
                <span>Model</span>
                <input
                  value={draft.model}
                  onChange={(e) => setDraft({ ...draft, model: e.target.value })}
                />
              </label>
              <label className="field">
                <span>Thinking / effort</span>
                <select
                  value={draft.reasoning_effort ?? ""}
                  onChange={(e) =>
                    setDraft({ ...draft, reasoning_effort: e.target.value })
                  }
                >
                  <option value="">Off</option>
                  <option value="low">Low</option>
                  <option value="medium">Medium</option>
                  <option value="high">High</option>
                  <option value="max">Max</option>
                </select>
              </label>
              <label className="field">
                <span>API key</span>
                <input
                  type="password"
                  value={draft.api_key ?? ""}
                  placeholder="sk-…"
                  onChange={(e) => setDraft({ ...draft, api_key: e.target.value })}
                />
              </label>
            </>
          ) : null}

          {tab === "agent" ? (
            <>
              <label className="field">
                <span>Approval</span>
                <select
                  value={draft.approval}
                  onChange={(e) =>
                    setDraft({
                      ...draft,
                      approval: e.target.value as Settings["approval"],
                    })
                  }
                >
                  <option value="ask">始终询问 (ask)</option>
                  <option value="auto">必要时询问 (auto)</option>
                  <option value="yolo">完全自动 (yolo)</option>
                </select>
              </label>
              <label className="field field-row">
                <span>Plan mode 默认</span>
                <input
                  type="checkbox"
                  checked={!!draft.plan_mode}
                  onChange={(e) =>
                    setDraft({ ...draft, plan_mode: e.target.checked })
                  }
                />
              </label>
            </>
          ) : null}

          {tab === "workspace" ? (
            <label className="field">
              <span>Workspace</span>
              <input
                value={draft.workspace}
                onChange={(e) => setDraft({ ...draft, workspace: e.target.value })}
              />
            </label>
          ) : null}

          {tab === "about" ? (
            <div className="about-block">
              <p>
                <strong>Hermit</strong> desktop 1.1.0
              </p>
              <p>
                Engine: <code>{engine}</code>
              </p>
              <p className="muted">暗色色卡 · 本地 agent 工作台</p>
            </div>
          ) : null}

          <div className="modal-actions">
            <button type="button" onClick={onClose}>
              Cancel
            </button>
            {tab !== "about" ? (
              <button
                type="button"
                className="primary"
                onClick={() => {
                  onUseProvider(draft.provider, draft.model, draft.api_key);
                  onSave(draft);
                  onClose();
                }}
              >
                Save
              </button>
            ) : (
              <button type="button" className="primary" onClick={onClose}>
                Close
              </button>
            )}
          </div>
        </div>
      </div>
    </div>
  );
}
