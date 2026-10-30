import type { ConsentRequest } from "@/lib/bridge";

type Props = {
  req: ConsentRequest;
  onAnswer: (a: "deny" | "once" | "always_tool" | "always_prefix") => void;
};

export function ConsentModal({ req, onAnswer }: Props) {
  return (
    <div className="consent">
      <div className="consent-card">
        <h3>Allow {req.tool}?</h3>
        <pre>{req.detail}</pre>
        <div className="consent-actions">
          <button type="button" onClick={() => onAnswer("deny")}>
            Deny
          </button>
          <button type="button" onClick={() => onAnswer("always_prefix")}>
            Always prefix
          </button>
          <button type="button" onClick={() => onAnswer("always_tool")}>
            Always tool
          </button>
          <button type="button" className="primary" onClick={() => onAnswer("once")}>
            Allow once
          </button>
        </div>
      </div>
    </div>
  );
}
