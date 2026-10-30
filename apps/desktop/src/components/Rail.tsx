import type { SessionInfo } from "@/lib/bridge";

type Props = {
  sessions: SessionInfo[];
  activeId: string | null;
  workspace: string;
  query: string;
  onQuery: (q: string) => void;
  onNew: () => void;
  onOpen: (id: string) => void;
  onSettings: () => void;
};

export function Rail({
  sessions,
  activeId,
  workspace,
  query,
  onQuery,
  onNew,
  onOpen,
  onSettings,
}: Props) {
  const filtered = sessions.filter(
    (s) => !query || s.title.toLowerCase().includes(query.toLowerCase()),
  );
  return (
    <aside className="rail">
      <div className="brand">
        <div className="brand-mark">H</div>
        <div>
          <div className="brand-name">Hermit</div>
          <div className="brand-sub">local coding agent</div>
        </div>
      </div>

      <button type="button" className="btn-new" onClick={onNew}>
        + New session
      </button>

      <div className="rail-sec">
        <span>Sessions</span>
      </div>
      <input
        className="sess-search"
        type="search"
        placeholder="Search sessions"
        value={query}
        onChange={(e) => onQuery(e.target.value)}
      />
      <div className="sessions">
        {filtered.map((s) => (
          <button
            key={s.id}
            type="button"
            className={`sess${s.id === activeId ? " active" : ""}`}
            onClick={() => onOpen(s.id)}
          >
            <div className="sess-title">{s.title}</div>
            <div className="sess-meta">
              {new Date(s.updated_at).toLocaleString()}
            </div>
          </button>
        ))}
      </div>

      <div className="rail-foot">
        <div className="workspace" title={workspace}>
          {workspace}
        </div>
        <div className="rail-actions">
          <button type="button" className="icon-btn" onClick={onSettings}>
            Settings
          </button>
        </div>
      </div>
    </aside>
  );
}
