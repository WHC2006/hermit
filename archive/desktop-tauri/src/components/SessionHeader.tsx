import { HermitMark, type HermitMood } from "@/components/Icons";
import conv from "@/dsh/conversation/ConversationRoot.module.css";

type Props = {
  workspaceLabel: string;
  folder?: string | null;
  title: string;
  mood: HermitMood;
  status?: string;
  engine: string;
};

export function SessionHeader({
  workspaceLabel,
  folder,
  title,
  mood,
  status,
  engine,
}: Props) {
  return (
    <header className={conv.header}>
      <div className={conv.titleRow}>
        <HermitMark size={18} mood={mood} />
        <div style={{ minWidth: 0, flex: 1 }}>
          <div
            style={{
              display: "flex",
              alignItems: "center",
              gap: 8,
              minWidth: 0,
            }}
          >
            <span
              style={{
                overflow: "hidden",
                textOverflow: "ellipsis",
                whiteSpace: "nowrap",
                fontSize: 14,
                fontWeight: 500,
                color: "var(--dsw-alias-label-primary)",
              }}
            >
              {title}
            </span>
            <span className="hermit-engine-chip" data-mode={engine}>
              {engine}
            </span>
          </div>
          <div
            style={{
              fontSize: 12,
              color: "var(--dsw-alias-label-tertiary)",
              overflow: "hidden",
              textOverflow: "ellipsis",
              whiteSpace: "nowrap",
            }}
          >
            {workspaceLabel}
            {folder ? ` / ${folder}` : ""}
            {status ? ` · ${status}` : ""}
          </div>
        </div>
      </div>
    </header>
  );
}
