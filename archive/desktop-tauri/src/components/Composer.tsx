import { useEffect, useMemo, useRef, useState } from "react";
import type { AttachmentInfo, Settings, UsageInfo } from "@/lib/bridge";
import {
  IconChevronDown,
  IconPlus,
  IconSend,
  IconSparkle,
  IconStop,
} from "@/components/Icons";
import bar from "@/dsh/conversation/InputBar.module.css";

const APPROVALS: {
  value: Settings["approval"];
  label: string;
  desc: string;
}[] = [
  {
    value: "ask",
    label: "始终询问",
    desc: "只读自动；其余操作需确认",
  },
  {
    value: "auto",
    label: "必要时询问",
    desc: "常规修改/命令自动；高风险再问",
  },
  {
    value: "yolo",
    label: "完全自动",
    desc: "不打断；全部自行完成",
  },
];

const EFFORTS: { value: string; label: string }[] = [
  { value: "", label: "Off" },
  { value: "low", label: "Low" },
  { value: "high", label: "High" },
  { value: "max", label: "Max" },
];

export type SlashCommand = {
  cmd: string;
  desc: string;
  run: () => void | Promise<void>;
};

export type MainView = "chat" | "plan" | "bash";

type Props = {
  value: string;
  busy: boolean;
  settings: Settings;
  models: string[];
  attachments: AttachmentInfo[];
  usage: UsageInfo;
  slashCommands: SlashCommand[];
  fileSuggestions: string[];
  view: MainView;
  hero?: boolean;
  sendBlocked?: boolean;
  sendBlockedReason?: string;
  onChange: (v: string) => void;
  onSend: () => void;
  onStop: () => void;
  onSettingsPatch: (patch: Partial<Settings>) => void;
  onAttach: () => void;
  onRemoveAttach: (id: string) => void;
  onQueryFiles: (q: string) => void;
  onInsert: (snippet: string) => void;
  onView: (v: MainView) => void;
  dragging?: boolean;
};

export function Composer({
  value,
  busy,
  settings,
  models,
  attachments,
  usage,
  slashCommands,
  fileSuggestions,
  view: _view,
  hero,
  sendBlocked,
  sendBlockedReason,
  onChange,
  onSend,
  onStop,
  onSettingsPatch,
  onAttach,
  onRemoveAttach,
  onQueryFiles,
  onInsert,
  onView: _onView,
  dragging,
}: Props) {
  void _view;
  void _onView;
  const isHero = !!hero;
  const ref = useRef<HTMLTextAreaElement>(null);
  const [menu, setMenu] = useState<"model" | "approval" | null>(null);
  const [palIdx, setPalIdx] = useState(0);

  const slash = useMemo(() => {
    const m = value.match(/(?:^|\n)\/([^\s]*)$/);
    if (!m) return null;
    const q = m[1].toLowerCase();
    return slashCommands.filter(
      (c) => c.cmd.slice(1).startsWith(q) || c.cmd.includes(q),
    );
  }, [value, slashCommands]);

  const atQuery = useMemo(() => {
    const m = value.match(/@([^\s]*)$/);
    return m ? m[1] : null;
  }, [value]);

  useEffect(() => {
    if (atQuery !== null) onQueryFiles(atQuery);
  }, [atQuery, onQueryFiles]);

  useEffect(() => {
    setPalIdx(0);
  }, [slash, atQuery, fileSuggestions]);

  useEffect(() => {
    const el = ref.current;
    if (!el) return;
    el.style.height = "auto";
    const floor = isHero ? 52 : 36;
    const next = Math.min(220, Math.max(floor, el.scrollHeight + 2));
    el.style.height = `${next}px`;
  }, [value, isHero]);

  const replaceTrigger = (re: RegExp, insert: string) => {
    const next = value.replace(re, insert);
    onChange(next);
    onInsert(insert);
  };

  const approvalLabel =
    APPROVALS.find((a) => a.value === settings.approval)?.label ??
    settings.approval;
  const effort = settings.reasoning_effort ?? "";
  const effortLabel =
    EFFORTS.find((e) => e.value === effort)?.label ?? (effort || "Off");

  const blocked = !!sendBlocked && !busy;
  const canSend =
    !blocked && !busy && (!!value.trim() || attachments.length > 0);

  return (
    <div className={`${bar.root}${isHero ? ` ${bar.hero}` : ""}`}>
      {sendBlockedReason ? (
        <div className={bar.notice}>{sendBlockedReason}</div>
      ) : null}

      <div className={bar.card}>
        {dragging ? (
          <div className="hermit-drop-overlay">Drop files to attach</div>
        ) : null}

        <div className={bar.overlayAnchor}>
          {slash && slash.length > 0 ? (
            <div className="hermit-palette" role="listbox">
              {slash.map((c, i) => (
                <button
                  key={c.cmd}
                  type="button"
                  className={i === palIdx ? "active" : ""}
                  onMouseDown={(e) => {
                    e.preventDefault();
                    void c.run();
                    onChange(
                      value.replace(/(?:^|\n)\/[^\s]*$/, "").trimStart(),
                    );
                  }}
                >
                  <span className="pal-cmd">{c.cmd}</span>
                  <span className="pal-desc">{c.desc}</span>
                </button>
              ))}
            </div>
          ) : null}

          {atQuery !== null && fileSuggestions.length > 0 ? (
            <div className="hermit-palette" role="listbox">
              {fileSuggestions.map((p, i) => (
                <button
                  key={p}
                  type="button"
                  className={i === palIdx ? "active" : ""}
                  onMouseDown={(e) => {
                    e.preventDefault();
                    replaceTrigger(/@[^\s]*$/, `\`${p}\` `);
                  }}
                >
                  <span className="pal-cmd">{p}</span>
                  <span className="pal-desc">Insert path</span>
                </button>
              ))}
            </div>
          ) : null}
        </div>

        {attachments.length > 0 ? (
          <div className="hermit-attach-rail">
            {attachments.map((a) => (
              <div key={a.id} className="hermit-attach-chip" title={a.path}>
                <span>{a.name}</span>
                <button
                  type="button"
                  aria-label="Remove"
                  onClick={() => onRemoveAttach(a.id)}
                >
                  ×
                </button>
              </div>
            ))}
          </div>
        ) : null}

        <div className={bar.scroll}>
          <textarea
            ref={ref}
            className="hermit-textarea"
            rows={2}
            placeholder={
              blocked
                ? "Engine required to send…"
                : isHero
                  ? "Ask Hermit to build, fix, or explore…"
                  : "Describe a task, / commands, @ files…"
            }
            value={value}
            disabled={blocked}
            onChange={(e) => onChange(e.target.value)}
            onKeyDown={(e) => {
              const items =
                slash && slash.length > 0
                  ? slash
                  : atQuery !== null
                    ? fileSuggestions
                    : null;
              if (items && items.length > 0) {
                if (e.key === "ArrowDown") {
                  e.preventDefault();
                  setPalIdx((i) => (i + 1) % items.length);
                  return;
                }
                if (e.key === "ArrowUp") {
                  e.preventDefault();
                  setPalIdx((i) => (i - 1 + items.length) % items.length);
                  return;
                }
                if (e.key === "Enter" || e.key === "Tab") {
                  e.preventDefault();
                  if (slash && slash.length > 0) {
                    const c = slash[palIdx];
                    void c.run();
                    onChange(
                      value.replace(/(?:^|\n)\/[^\s]*$/, "").trimStart(),
                    );
                  } else if (atQuery !== null) {
                    const p = fileSuggestions[palIdx];
                    if (p) replaceTrigger(/@[^\s]*$/, `\`${p}\` `);
                  }
                  return;
                }
                if (e.key === "Escape") {
                  e.preventDefault();
                  onChange(
                    value
                      .replace(/(?:^|\n)\/[^\s]*$/, "")
                      .replace(/@[^\s]*$/, ""),
                  );
                  return;
                }
              }
              if (
                e.key === "Enter" &&
                !e.shiftKey &&
                !e.nativeEvent.isComposing
              ) {
                e.preventDefault();
                if (canSend) onSend();
              }
            }}
          />
        </div>

        <div className={bar.row}>
          <div className={bar.tools}>
            <button
              type="button"
              className={bar.add}
              title="Attach"
              onClick={onAttach}
              disabled={blocked}
            >
              <IconPlus size={14} />
            </button>
            <div className={bar.modes}>
              <div style={{ position: "relative" }}>
                <button
                  type="button"
                  className="hermit-toolbar-btn"
                  disabled={blocked}
                  onClick={() =>
                    setMenu(menu === "approval" ? null : "approval")
                  }
                >
                  <span
                    style={{
                      width: 6,
                      height: 6,
                      borderRadius: 99,
                      background: "var(--dsw-alias-state-business-primary)",
                    }}
                  />
                  {approvalLabel}
                  <IconChevronDown size={12} />
                </button>
                {menu === "approval" ? (
                  <div className="hermit-chip-menu">
                    <div className="menu-section">Autonomy</div>
                    {APPROVALS.map((a) => (
                      <button
                        key={a.value}
                        type="button"
                        className={
                          a.value === settings.approval ? "active" : ""
                        }
                        onClick={() => {
                          onSettingsPatch({ approval: a.value });
                          setMenu(null);
                        }}
                      >
                        <strong>{a.label}</strong>
                        <span className="menu-desc">{a.desc}</span>
                      </button>
                    ))}
                  </div>
                ) : null}
              </div>

              <button
                type="button"
                className="hermit-toolbar-btn"
                disabled={blocked}
                onClick={() =>
                  onSettingsPatch({ plan_mode: !settings.plan_mode })
                }
              >
                Plan{settings.plan_mode ? " · on" : ""}
              </button>
            </div>
          </div>

          <div className={bar.trailing}>
            <div style={{ position: "relative" }}>
              <button
                type="button"
                className="hermit-toolbar-btn"
                disabled={blocked}
                onClick={() => setMenu(menu === "model" ? null : "model")}
              >
                <IconSparkle size={12} />
                <strong>{settings.model}</strong>
                <span>· {effortLabel}</span>
                <IconChevronDown size={12} />
              </button>
              {menu === "model" ? (
                <div className="hermit-chip-menu">
                  <div className="menu-section">Models</div>
                  {models.map((m) => (
                    <button
                      key={m}
                      type="button"
                      className={m === settings.model ? "active" : ""}
                      onClick={() => onSettingsPatch({ model: m })}
                    >
                      {m}
                    </button>
                  ))}
                  <div className="menu-section">Thinking</div>
                  <div className="hermit-effort-row">
                    {EFFORTS.map((e) => (
                      <button
                        key={e.label}
                        type="button"
                        className={
                          (settings.reasoning_effort ?? "") === e.value
                            ? "active"
                            : ""
                        }
                        onClick={() => {
                          onSettingsPatch({ reasoning_effort: e.value });
                          setMenu(null);
                        }}
                      >
                        {e.label}
                      </button>
                    ))}
                  </div>
                </div>
              ) : null}
            </div>

            <span
              className="hermit-toolbar-btn"
              title="Context usage"
              style={{ cursor: "default" }}
            >
              {usage.pct > 0 ? `${Math.round(usage.pct)}%` : "ctx"}
            </span>

            {busy ? (
              <button type="button" className="hermit-send stop" onClick={onStop}>
                <IconStop size={12} />
                Stop
              </button>
            ) : (
              <button
                type="button"
                className={bar.primary}
                disabled={!canSend}
                onClick={onSend}
                aria-label="Send"
              >
                <IconSend size={16} />
              </button>
            )}
          </div>
        </div>
      </div>
    </div>
  );
}
