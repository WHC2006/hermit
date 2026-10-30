import { useEffect, useMemo, useRef, useState } from "react";
import type { SessionInfo } from "@/lib/bridge";
import {
  HermitMark,
  IconFolder,
  IconGear,
  IconPencil,
  IconPin,
  IconPlus,
  IconSearch,
  IconTrash,
} from "@/components/Icons";
import browser from "@/dsh/workspace/WorkspaceBrowser.module.css";
import rows from "@/dsh/workspace/Rows.module.css";
import sidebar from "@/dsh/workspace/SidebarRoot.module.css";

type Props = {
  sessions: SessionInfo[];
  activeId: string | null;
  workspace: string;
  query: string;
  engine: string;
  onQuery: (q: string) => void;
  onNew: () => void;
  onOpen: (id: string) => void;
  onRename: (id: string, title: string) => void;
  onDelete: (id: string) => void;
  onPin?: (id: string) => void;
  onSetFolder?: (id: string, folder: string | null) => void;
  onSettings: () => void;
  onPickWorkspace: () => void;
};

function normalizeTs(ts: number): number {
  if (ts > 0 && ts < 1e12) return ts * 1000;
  return ts;
}

function relTime(ts: number): string {
  const t = normalizeTs(ts);
  const d = Date.now() - t;
  if (d < 0 || Number.isNaN(d)) return "";
  if (d < 60_000) return "just now";
  if (d < 3600_000) return `${Math.floor(d / 60_000)}m`;
  if (d < 86400_000) return `${Math.floor(d / 3600_000)}h`;
  if (d < 7 * 86400_000) return `${Math.floor(d / 86400_000)}d`;
  return new Date(t).toLocaleDateString();
}

const UUID_RE =
  /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i;

function sessionLabel(s: SessionInfo): string {
  const t = (s.title || "").trim();
  if (!t || UUID_RE.test(t) || t === s.id) return "New session";
  return t;
}

export function Rail({
  sessions,
  activeId,
  workspace,
  query,
  engine,
  onQuery,
  onNew,
  onOpen,
  onRename,
  onDelete,
  onPin,
  onSetFolder,
  onSettings,
  onPickWorkspace,
}: Props) {
  const [searchOpen, setSearchOpen] = useState(false);
  const [collapsed, setCollapsed] = useState<Record<string, boolean>>({});
  const searchRef = useRef<HTMLInputElement>(null);
  const filtered = sessions.filter(
    (s) =>
      !query ||
      sessionLabel(s).toLowerCase().includes(query.toLowerCase()) ||
      s.title.toLowerCase().includes(query.toLowerCase()),
  );
  const groups = useMemo(() => {
    const map = new Map<string, SessionInfo[]>();
    for (const s of filtered) {
      const key = s.folder?.trim() || "";
      const list = map.get(key) ?? [];
      list.push(s);
      map.set(key, list);
    }
    return [...map.entries()].sort(([a], [b]) => {
      if (!a) return 1;
      if (!b) return -1;
      return a.localeCompare(b);
    });
  }, [filtered]);

  const wsLabel =
    workspace === "." || !workspace
      ? "workspace"
      : workspace.split(/[/\\]/).filter(Boolean).pop() || workspace;

  useEffect(() => {
    if (searchOpen) searchRef.current?.focus();
  }, [searchOpen]);

  return (
    <aside className={sidebar.root}>
      <div className={sidebar.logoRow}>
        <button type="button" className={sidebar.brand} onClick={onNew}>
          <span className={sidebar.brandIdentity}>
            <span className={sidebar.brandMark}>
              <HermitMark size={22} />
            </span>
            <span className={sidebar.brandName}>
              <span className={sidebar.fallbackBrandName}>Hermit</span>
            </span>
          </span>
        </button>
        <button
          type="button"
          className={sidebar.iconButton}
          aria-label="Settings"
          title={`engine · ${engine}`}
          onClick={onSettings}
        >
          <IconGear size={16} />
        </button>
      </div>

      <button type="button" className={sidebar.newSession} onClick={onNew}>
        <span className={sidebar.newSessionContent}>
          <IconPlus size={16} />
          <span className={sidebar.newSessionLabel}>New session</span>
        </span>
      </button>

      <div className={browser.root}>
        <div className={browser.sectionHeader}>
          <button
            type="button"
            className={browser.iconButton}
            title={workspace}
            onClick={onPickWorkspace}
          >
            <IconFolder size={16} />
          </button>
          <button
            type="button"
            className={browser.iconButton}
            aria-label="Search"
            onClick={() => setSearchOpen((v) => !v)}
          >
            <IconSearch size={16} />
          </button>
        </div>

        {searchOpen ? (
          <input
            ref={searchRef}
            className={browser.searchInput}
            value={query}
            placeholder="Search sessions"
            onChange={(e) => onQuery(e.target.value)}
          />
        ) : null}

        <button
          type="button"
          className={rows.projectRow}
          title={workspace}
          onClick={onPickWorkspace}
        >
          <span className={rows.slot}>
            <IconFolder size={16} />
          </span>
          <span className={rows.title}>{wsLabel}</span>
          <span className={rows.time}>{engine}</span>
        </button>

        <div className={browser.listArea}>
          <div className={browser.list}>
            {groups.map(([folder, list]) => {
              const key = folder || "__ungrouped";
              const isCollapsed = !!collapsed[key];
              return (
                <div key={key} className={browser.groupSection}>
                  {folder ? (
                    <button
                      type="button"
                      className={rows.projectRow}
                      onClick={() =>
                        setCollapsed((c) => ({ ...c, [key]: !c[key] }))
                      }
                    >
                      <span className={rows.title}>{folder}</span>
                      <span className={rows.time}>
                        {isCollapsed ? "▸" : "▾"}
                      </span>
                    </button>
                  ) : null}
                  {!isCollapsed
                    ? list.map((s) => {
                        const selected = s.id === activeId;
                        return (
                          <div
                            key={s.id}
                            className={`${rows.sessionRow}${selected ? ` ${rows.selected}` : ""}`}
                            onClick={() => onOpen(s.id)}
                            onKeyDown={(e) => {
                              if (e.key === "Enter") onOpen(s.id);
                            }}
                            role="button"
                            tabIndex={0}
                          >
                            <span className={rows.title}>{sessionLabel(s)}</span>
                            <span className={rows.rowResting}>
                              {s.pinned ? (
                                <span className={rows.pinIndicator}>📌</span>
                              ) : null}
                              <span className={rows.time}>
                                {relTime(s.updated_at)}
                              </span>
                            </span>
                            <div
                              className={`${rows.rowActions} hermit-row-actions`}
                            >
                              {onPin ? (
                                <button
                                  type="button"
                                  className={browser.iconButton}
                                  title="Pin"
                                  onClick={(e) => {
                                    e.stopPropagation();
                                    onPin(s.id);
                                  }}
                                >
                                  <IconPin size={14} />
                                </button>
                              ) : null}
                              <button
                                type="button"
                                className={browser.iconButton}
                                title="Rename"
                                onClick={(e) => {
                                  e.stopPropagation();
                                  const title = window.prompt(
                                    "Rename",
                                    sessionLabel(s),
                                  );
                                  if (title?.trim())
                                    onRename(s.id, title.trim());
                                }}
                              >
                                <IconPencil size={14} />
                              </button>
                              {onSetFolder ? (
                                <button
                                  type="button"
                                  className={browser.iconButton}
                                  title="Folder"
                                  onClick={(e) => {
                                    e.stopPropagation();
                                    const next = window.prompt(
                                      "Folder (empty to clear)",
                                      s.folder ?? "",
                                    );
                                    if (next === null) return;
                                    onSetFolder(s.id, next.trim() || null);
                                  }}
                                >
                                  <IconFolder size={14} />
                                </button>
                              ) : null}
                              <button
                                type="button"
                                className={browser.iconButton}
                                title="Delete"
                                onClick={(e) => {
                                  e.stopPropagation();
                                  onDelete(s.id);
                                }}
                              >
                                <IconTrash size={14} />
                              </button>
                            </div>
                          </div>
                        );
                      })
                    : null}
                </div>
              );
            })}
          </div>
        </div>
      </div>
    </aside>
  );
}
