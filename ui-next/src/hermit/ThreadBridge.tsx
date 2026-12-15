import { useEffect } from "react";
import { useThreadList } from "@openuidev/react-ui";

/** Inside AgentInterface: sync OpenUI selected thread to Hermit session id. */
export function ThreadBridge({ sessionId }: { sessionId: string | null }) {
  const selectThread = useThreadList((s) => s.selectThread);
  const loadThreads = useThreadList((s) => s.loadThreads);
  const selected = useThreadList((s) => s.selectedThreadId);

  useEffect(() => {
    if (!sessionId) return;
    let cancelled = false;
    void (async () => {
      try {
        await loadThreads();
      } catch {
        /* list may already be warm */
      }
      if (cancelled) return;
      if (selected !== sessionId) selectThread(sessionId);
    })();
    return () => {
      cancelled = true;
    };
  }, [sessionId, loadThreads, selectThread, selected]);

  return null;
}
