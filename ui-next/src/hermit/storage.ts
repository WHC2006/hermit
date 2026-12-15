import type {
  ChatStorage,
  Message,
  Thread,
  ThreadStorage,
  UserMessage,
} from "@openuidev/react-ui";
import { hermitApi, type HermitMessage } from "./api";

function mapMsg(m: HermitMessage, i: number): Message | null {
  const role = (m.role || "").toLowerCase();
  const content =
    typeof m.content === "string"
      ? m.content
      : typeof m.text === "string"
        ? m.text
        : "";
  if (role === "user") {
    return { id: `u-${i}`, role: "user", content } as UserMessage;
  }
  if (role === "assistant" || role === "bot") {
    /* Skip empty tool-only frames; keep prose. */
    if (!content.trim() && m.tool_calls) return null;
    return {
      id: `a-${i}`,
      role: "assistant",
      content: content || "(tool call)",
    } as Message;
  }
  return null;
}

const threadStore: ThreadStorage = {
  async listThreads() {
    const list = await hermitApi.sessions();
    const threads: Thread[] = (list.sessions || []).map((s) => ({
      id: s.id,
      title: s.title || s.id.slice(0, 8),
      createdAt: s.mtime ? s.mtime * 1000 : Date.now(),
    }));
    return { threads };
  },

  async createThread(firstMessage: UserMessage) {
    const r = await hermitApi.newSession();
    const st = await hermitApi.state();
    const id = r.session || st.session || crypto.randomUUID();
    const title =
      typeof firstMessage.content === "string"
        ? firstMessage.content.slice(0, 48)
        : "New chat";
    return { id, title, createdAt: Date.now() };
  },

  async getMessages(threadId: string) {
    try {
      const st = await hermitApi.state();
      /* Avoid no-op switchSession: server discards 旁问 when the session changes. */
      if (st.session !== threadId) await hermitApi.switchSession(threadId);
    } catch {
      /* may already be current */
    }
    const snap = await hermitApi.session(0);
    const out: Message[] = [];
    (snap.messages || []).forEach((m, i) => {
      const mapped = mapMsg(m, i);
      if (mapped) out.push(mapped);
    });
    return out;
  },

  async updateThread(thread: Thread) {
    return thread;
  },

  async deleteThread(_id: string) {
    /* Preview: leave Hermit sessions intact (delete API needs care). */
  },
};

export function createHermitStorage(): ChatStorage {
  return { thread: threadStore };
}
