import { EventType } from "@ag-ui/core";
import type { ChatLLM, Message, StreamProtocolAdapter } from "@openuidev/react-ui";
import { ApiError, eventsUrl, hermitApi } from "./api";
import {
  appendThink,
  applyToolResult,
  beginTurn,
  endThink,
  finishTurn,
  upsertTool,
} from "./timeline";

/** NDJSON of AG-UI events — our streamProtocol parses line by line. */
const ndjsonProtocol: StreamProtocolAdapter = {
  async *parse(response: Response) {
    if (!response.body) return;
    const reader = response.body.getReader();
    const dec = new TextDecoder();
    let buf = "";
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      buf += dec.decode(value, { stream: true });
      const lines = buf.split("\n");
      buf = lines.pop() || "";
      for (const line of lines) {
        const s = line.trim();
        if (!s) continue;
        yield JSON.parse(s);
      }
    }
    if (buf.trim()) yield JSON.parse(buf.trim());
  },
};

function userText(messages: Message[]): string {
  for (let i = messages.length - 1; i >= 0; i--) {
    const m = messages[i] as { role?: string; content?: unknown };
    if (m.role !== "user") continue;
    const c = m.content;
    if (typeof c === "string") return c;
    if (Array.isArray(c)) {
      return c
        .map((part) => {
          if (typeof part === "string") return part;
          if (part && typeof part === "object" && "text" in part)
            return String((part as { text?: string }).text || "");
          return "";
        })
        .join("");
    }
    return String(c ?? "");
  }
  return "";
}

function pushLine(
  controller: ReadableStreamDefaultController<Uint8Array>,
  enc: TextEncoder,
  ev: object,
) {
  controller.enqueue(enc.encode(JSON.stringify(ev) + "\n"));
}

function emitActivity(text: string) {
  try {
    window.dispatchEvent(new CustomEvent("hermit-activity", { detail: text }));
  } catch {
    /* ignore */
  }
}

/** Zero-width space: creates an AG-UI assistant message so our rail can mount
 * before the first prose token, without polluting the visible answer. */
const PLACEHOLDER = "\u200b";

/**
 * ChatLLM that drives Hermit's cst-webui/1 turn + SSE.
 * Prose → AG-UI TEXT_MESSAGE_*; think/tool → TurnTimeline side store
 * (rendered by HermitAssistantMessage).
 */
export function createHermitLLM(): ChatLLM {
  return {
    streamProtocol: ndjsonProtocol,
    async send({ messages, signal }) {
      const text = userText(messages).trim();
      const messageId = crypto.randomUUID();
      const enc = new TextEncoder();

      const stream = new ReadableStream<Uint8Array>({
        async start(controller) {
          let aguiStarted = false;
          let placeholderSent = false;

          const ensureAgui = () => {
            if (aguiStarted) return;
            pushLine(controller, enc, {
              type: EventType.TEXT_MESSAGE_START,
              messageId,
              role: "assistant",
            });
            aguiStarted = true;
          };

          /** Mount assistant bubble early for in-conversation timeline. */
          const ensureMounted = () => {
            ensureAgui();
            if (placeholderSent) return;
            pushLine(controller, enc, {
              type: EventType.TEXT_MESSAGE_CONTENT,
              messageId,
              delta: PLACEHOLDER,
            });
            placeholderSent = true;
          };

          const fail = (msg: string) => {
            beginTurn(messageId);
            ensureAgui();
            pushLine(controller, enc, {
              type: EventType.TEXT_MESSAGE_CONTENT,
              messageId,
              delta: msg,
            });
            pushLine(controller, enc, {
              type: EventType.TEXT_MESSAGE_END,
              messageId,
            });
            controller.close();
            emitActivity("");
          };

          if (!text) {
            fail("(empty message)");
            return;
          }

          beginTurn(messageId);

          let since = 0;
          try {
            const snap = await hermitApi.session(0);
            if (typeof snap.seq === "number") since = snap.seq;
            const p = snap.pending;
            if (p && p.type === "permission" && typeof p.id === "number") {
              window.dispatchEvent(
                new CustomEvent("hermit-permission", {
                  detail: { id: p.id, tool: p.tool, detail: p.detail },
                }),
              );
            }
          } catch {
            /* fresh connection: since=0 is fine */
          }

          try {
            await hermitApi.turn(text);
          } catch (e) {
            if (e instanceof ApiError && e.needKey) {
              try {
                window.dispatchEvent(new Event("hermit-need-key"));
              } catch {
                /* ignore */
              }
              fail(
                "Hermit 需要 API key。请用 --provider deepseek --api-key … 启动，或 POST /api/key。",
              );
              return;
            }
            fail(e instanceof Error ? e.message : String(e));
            return;
          }

          emitActivity("运行中…");

          const url = eventsUrl(since);
          try {
            const res = await fetch(url, {
              headers: { Accept: "text/event-stream" },
              credentials: "same-origin",
              signal,
            });
            if (!res.ok || !res.body) {
              fail(`SSE failed: HTTP ${res.status}`);
              return;
            }

            const reader = res.body.getReader();
            const dec = new TextDecoder();
            let buf = "";
            let ended = false;

            const prose = (delta: string) => {
              ensureAgui();
              pushLine(controller, enc, {
                type: EventType.TEXT_MESSAGE_CONTENT,
                messageId,
                delta,
              });
            };

            const handleEvent = (ev: Record<string, unknown>) => {
              const type = String(ev.type || "");

              if (type === "assistant_delta" && typeof ev.text === "string") {
                endThink(messageId);
                prose(ev.text);
              } else if (type === "think_delta" && typeof ev.text === "string") {
                ensureMounted();
                appendThink(messageId, ev.text);
                emitActivity("思考中…");
              } else if (type === "tool") {
                ensureMounted();
                endThink(messageId);
                upsertTool(messageId, ev);
                const name = String(ev.name || "tool");
                const phase = String(ev.phase || "…");
                emitActivity(`工具 ${name} · ${phase}`);
              } else if (type === "tool_result") {
                ensureMounted();
                applyToolResult(messageId, ev);
                emitActivity(`工具 ${String(ev.name || "tool")} 完成`);
              } else if (type === "status" && typeof ev.message === "string") {
                emitActivity(ev.message);
              } else if (type === "permission") {
                const id = Number(ev.id);
                if (Number.isFinite(id)) {
                  window.dispatchEvent(
                    new CustomEvent("hermit-permission", {
                      detail: {
                        id,
                        tool: String(ev.tool || ""),
                        detail: String(ev.detail || ""),
                      },
                    }),
                  );
                  emitActivity("等待审批…");
                }
              } else if (type === "ask_user") {
                emitActivity(
                  `提问：${String(ev.question || ev.text || "ask_user").slice(0, 80)}`,
                );
              } else if (type === "error") {
                prose(
                  `\n[error] ${String(ev.message || ev.error || "unknown")}\n`,
                );
              } else if (type === "turn_end") {
                endThink(messageId);
                finishTurn(messageId);
                ended = true;
              }
            };

            while (!ended) {
              const { done, value } = await reader.read();
              if (done) break;
              buf += dec.decode(value, { stream: true });
              const frames = buf.split("\n\n");
              buf = frames.pop() || "";
              for (const frame of frames) {
                if (!frame.trim() || frame.startsWith(":")) continue;
                let data = "";
                for (const line of frame.split("\n")) {
                  if (line.startsWith("data:"))
                    data += line.slice(5).replace(/^ /, "");
                }
                if (!data) continue;
                try {
                  handleEvent(JSON.parse(data) as Record<string, unknown>);
                } catch {
                  /* ignore malformed */
                }
              }
            }

            finishTurn(messageId);
            ensureAgui();
            pushLine(controller, enc, {
              type: EventType.TEXT_MESSAGE_END,
              messageId,
            });
            emitActivity("");
            try {
              reader.cancel();
            } catch {
              /* ignore */
            }
            controller.close();
          } catch (e) {
            if (signal.aborted) {
              try {
                await hermitApi.cancel();
              } catch {
                /* ignore */
              }
              finishTurn(messageId);
              if (aguiStarted) {
                pushLine(controller, enc, {
                  type: EventType.TEXT_MESSAGE_END,
                  messageId,
                });
              }
              emitActivity("");
              controller.close();
              return;
            }
            fail(e instanceof Error ? e.message : String(e));
          }
        },
      });

      return new Response(stream, {
        headers: { "Content-Type": "application/x-ndjson" },
      });
    },
  };
}
