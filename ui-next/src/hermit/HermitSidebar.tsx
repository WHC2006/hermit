import { useCallback, useEffect, useMemo, useState } from "react";
import { hermitApi, type HermitSessionList } from "./api";
import { SIDEBAR_DEFAULT } from "./layout";

type SessionRow = {
  id: string;
  title?: string;
  messages?: number;
  mtime?: number;
};

/** Compact relative time — same spirit as Harness ui-workspace `relativeTime` (zh). */
export function formatRelativeTime(mtimeSec?: number, now = Date.now()): string {
  if (mtimeSec == null || !Number.isFinite(mtimeSec)) return "";
  const sec = Math.max(0, Math.floor(now / 1000 - mtimeSec));
  if (sec < 45) return "刚刚";
  if (sec < 3600) return `${Math.floor(sec / 60)}分钟`;
  if (sec < 86400) return `${Math.floor(sec / 3600)}小时`;
  const days = Math.floor(sec / 86400);
  if (days < 30) return `${days}天`;
  return `${Math.floor(days / 30)}月`;
}

type Props = {
  currentId: string | null;
  connected: boolean;
  onSelect: (id: string) => void;
  onNew: () => void;
  width?: number;
};

export function HermitSidebar({
  currentId,
  connected,
  onSelect,
  onNew,
  width = SIDEBAR_DEFAULT,
}: Props) {
  const [sessions, setSessions] = useState<SessionRow[]>([]);
  const [q, setQ] = useState("");
  const [err, setErr] = useState("");

  const refresh = useCallback(async () => {
    try {
      const list: HermitSessionList = await hermitApi.sessions();
      setSessions(list.sessions || []);
      setErr("");
      return list;
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
      return null;
    }
  }, []);

  useEffect(() => {
    void refresh();
    const t = setInterval(() => void refresh(), 8000);
    return () => clearInterval(t);
  }, [refresh]);

  const filtered = useMemo(() => {
    const needle = q.trim().toLowerCase();
    if (!needle) return sessions;
    return sessions.filter(
      (s) =>
        (s.title || "").toLowerCase().includes(needle) ||
        s.id.toLowerCase().includes(needle),
    );
  }, [sessions, q]);

  return (
    <aside
      className="hermit-sidebar"
      style={{ width, flexBasis: width }}
      aria-label="会话侧栏"
    >
      <div className="hermit-sidebar__brand">
        <span className="hermit-sidebar__logo">Hermit</span>
        <button
          type="button"
          className="hermit-sidebar__collapse"
          title="侧栏宽度对齐 Harness 280px"
          aria-hidden
          tabIndex={-1}
        >
          ‹
        </button>
      </div>

      <button type="button" className="hermit-sidebar__new" onClick={onNew}>
        <span className="hermit-sidebar__new-ico" aria-hidden>
          +
        </span>
        <span>新会话</span>
      </button>

      <div className="hermit-sidebar__section">
        <div className="hermit-sidebar__section-h">
          <span>工作区</span>
        </div>
        <label className="hermit-sidebar__search">
          <span className="visually-hidden">搜索会话</span>
          <input
            value={q}
            onChange={(e) => setQ(e.target.value)}
            placeholder="搜索会话"
            autoComplete="off"
          />
        </label>
      </div>

      <ul className="hermit-sidebar__list" role="listbox" aria-label="会话列表">
        {filtered.map((s) => {
          const active = s.id === currentId;
          const title = (s.title || "").trim() || "(未命名)";
          const meta = [
            s.messages != null ? `${s.messages} 条` : null,
            formatRelativeTime(s.mtime) || null,
          ]
            .filter(Boolean)
            .join(" · ");
          return (
            <li key={s.id}>
              <button
                type="button"
                role="option"
                aria-selected={active}
                className={`hermit-sidebar__item${active ? " is-active" : ""}`}
                onClick={() => onSelect(s.id)}
                title={title}
              >
                <span className="hermit-sidebar__item-bar" aria-hidden />
                <span className="hermit-sidebar__item-body">
                  <span className="hermit-sidebar__item-title">{title}</span>
                  {meta ? (
                    <span className="hermit-sidebar__item-meta">{meta}</span>
                  ) : null}
                </span>
                <span className="hermit-sidebar__item-time">
                  {formatRelativeTime(s.mtime)}
                </span>
              </button>
            </li>
          );
        })}
        {!filtered.length ? (
          <li className="hermit-sidebar__empty">
            {err || (q ? "无匹配会话" : "还没有会话")}
          </li>
        ) : null}
      </ul>

      <div className="hermit-sidebar__foot">
        <span
          className={`hermit-sidebar__conn${connected ? " is-on" : ""}`}
          aria-live="polite"
        >
          <i aria-hidden />
          {connected ? "已连接" : "未连接"}
        </span>
      </div>
    </aside>
  );
}
