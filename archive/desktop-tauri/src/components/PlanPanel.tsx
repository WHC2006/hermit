export type PlanStep = {
  text: string;
  status: "pending" | "done" | "running";
};

export function parseTodo(text: string): PlanStep[] {
  if (!text.trim()) return [];
  return text
    .split("\n")
    .map((line) => line.trim())
    .filter(Boolean)
    .map((line) => {
      const m = line.match(/^[-*]\s*\[([ xX~])\]\s*(.*)$/);
      if (m) {
        const mark = m[1].toLowerCase();
        return {
          text: m[2] || line,
          status: mark === "x" ? "done" : mark === "~" ? "running" : "pending",
        } as PlanStep;
      }
      if (/^(done|✓|✔)/i.test(line)) {
        return { text: line.replace(/^(done|✓|✔)\s*/i, ""), status: "done" as const };
      }
      if (/^(wip|running|\.\.\.)/i.test(line)) {
        return {
          text: line.replace(/^(wip|running|\.\.\.)\s*/i, ""),
          status: "running" as const,
        };
      }
      return { text: line.replace(/^[-*]\s*/, ""), status: "pending" as const };
    });
}

type Props = {
  text: string;
  planMode: boolean;
  onClose: () => void;
  onTogglePlanMode: () => void;
};

export function PlanPanel({ text, planMode, onClose, onTogglePlanMode }: Props) {
  const steps = parseTodo(text);
  return (
    <div className="work-panel plan-panel">
      <div className="work-panel-head">
        <strong>计划</strong>
        <div className="work-panel-actions">
          <button
            type="button"
            className={planMode ? "active" : ""}
            onClick={onTogglePlanMode}
          >
            Plan mode {planMode ? "on" : "off"}
          </button>
          <button type="button" onClick={onClose}>
            关闭
          </button>
        </div>
      </div>
      {steps.length === 0 ? (
        <div className="work-empty">暂无计划步骤。Agent 写入 todo 后会出现在这里。</div>
      ) : (
        <ol className="plan-steps">
          {steps.map((s, i) => (
            <li key={`${i}-${s.text}`} className={`plan-step ${s.status}`}>
              <span className="plan-mark" aria-hidden>
                {s.status === "done" ? "✓" : s.status === "running" ? "…" : "○"}
              </span>
              <span className="plan-text">{s.text}</span>
            </li>
          ))}
        </ol>
      )}
    </div>
  );
}
