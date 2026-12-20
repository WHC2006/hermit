import { useEffect, useMemo, useRef, useState } from "react";

export type PaletteAction = {
  id: string;
  label: string;
  hint?: string;
  run: () => void;
};

type PaletteProps = {
  open: boolean;
  actions: PaletteAction[];
  onClose: () => void;
};

/**
 * Keyboard command palette (Ctrl/Cmd+P, F1). Every entry is also reachable
 * by touch from the top bar / sheets, because a phone has no Ctrl key.
 */
export function Palette({ open, actions, onClose }: PaletteProps) {
  const [q, setQ] = useState("");
  const [pick, setPick] = useState(0);
  const inputRef = useRef<HTMLInputElement | null>(null);

  useEffect(() => {
    if (!open) return;
    setQ("");
    setPick(0);
    const t = setTimeout(() => inputRef.current?.focus(), 20);
    return () => clearTimeout(t);
  }, [open]);

  const items = useMemo(() => {
    const needle = q.trim().toLowerCase();
    if (!needle) return actions;
    return actions.filter((a) =>
      `${a.label} ${a.hint || ""}`.toLowerCase().includes(needle),
    );
  }, [actions, q]);

  useEffect(() => {
    if (pick >= items.length) setPick(0);
  }, [items.length, pick]);

  if (!open) return null;

  const run = (a: PaletteAction | undefined) => {
    if (!a) return;
    onClose();
    a.run();
  };

  return (
    <div
      className="palette-layer"
      role="dialog"
      aria-modal="true"
      aria-label="命令面板"
      onMouseDown={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <div className="palette">
        <input
          ref={inputRef}
          className="palette-input"
          type="search"
          value={q}
          placeholder="输入命令名，↑↓ 选择，Enter 执行"
          autoComplete="off"
          autoCapitalize="off"
          autoCorrect="off"
          spellCheck={false}
          aria-label="搜索命令"
          onChange={(e) => {
            setQ(e.target.value);
            setPick(0);
          }}
          onKeyDown={(e) => {
            if (e.key === "ArrowDown") {
              e.preventDefault();
              if (items.length) setPick((pick + 1) % items.length);
            } else if (e.key === "ArrowUp") {
              e.preventDefault();
              if (items.length)
                setPick((pick - 1 + items.length) % items.length);
            } else if (e.key === "Enter") {
              e.preventDefault();
              const composing =
                e.nativeEvent.isComposing === true ||
                (e.nativeEvent as unknown as { keyCode?: number }).keyCode === 229;
              if (!composing) run(items[pick]);
            } else if (e.key === "Escape") {
              e.preventDefault();
              e.stopPropagation();
              onClose();
            }
          }}
        />
        <div className="palette-list" role="listbox" aria-label="命令">
          {items.length ? (
            items.map((a, i) => (
              <button
                key={a.id}
                type="button"
                role="option"
                aria-selected={i === pick}
                className={`palette-item${i === pick ? " is-on" : ""}`}
                onMouseEnter={() => setPick(i)}
                onClick={() => run(a)}
              >
                <span className="palette-item__label">{a.label}</span>
                {a.hint ? (
                  <span className="palette-item__hint">{a.hint}</span>
                ) : null}
              </button>
            ))
          ) : (
            <div className="palette-empty">没有匹配的命令</div>
          )}
        </div>
        <div className="palette-foot">
          Ctrl+P 命令 · Ctrl+K 会话 · Ctrl+B 侧栏 · Ctrl+J 右栏 · Shift+Tab
          审批 · Ctrl+` 终端 · Esc 关闭
        </div>
      </div>
    </div>
  );
}
