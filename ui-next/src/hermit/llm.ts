import { EventType } from "@ag-ui/core";
import type { ChatLLM, Message, StreamProtocolAdapter } from "@openuidev/react-ui";
import { ApiError, eventsUrl, hermitApi } from "./api";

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

/**
 * ChatLLM that drives Hermit's cst-webui/1 turn + SSE, mapped to AG-UI
 * text-message events so AgentInterface can render the stream.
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
          const fail = (msg: string) => {
            pushLine(controller, enc, {
              type: EventType.TEXT_MESSAGE_START,
              messageId,
              role: "assistant",
            });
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
          };

          if (!text) {
            fail("(empty message)");
            return;
          }

          let since = 0;
          try {
            const snap = await hermitApi.session(0);
            if (typeof snap.seq === "number") since = snap.seq;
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
                "Hermit needs an API key. Open the classic shell at / and set one, or POST /api/key.",
              );
              return;
            }
            fail(e instanceof Error ? e.message : String(e));
            return;
          }

          pushLine(controller, enc, {
            type: EventType.TEXT_MESSAGE_START,
            messageId,
            role: "assistant",
          });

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

            const handleEvent = (ev: {
              type?: string;
              text?: string;
              message?: string;
              error?: string;
            }) => {
              if (ev.type === "assistant_delta" && ev.text) {
                pushLine(controller, enc, {
                  type: EventType.TEXT_MESSAGE_CONTENT,
                  messageId,
                  delta: ev.text,
                });
              } else if (ev.type === "error") {
                pushLine(controller, enc, {
                  type: EventType.TEXT_MESSAGE_CONTENT,
                  messageId,
                  delta: `\n[error] ${ev.message || ev.error || "unknown"}\n`,
                });
              } else if (ev.type === "turn_end") {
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
                  handleEvent(JSON.parse(data));
                } catch {
                  /* ignore malformed */
                }
              }
            }

            pushLine(controller, enc, {
              type: EventType.TEXT_MESSAGE_END,
              messageId,
            });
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
              pushLine(controller, enc, {
                type: EventType.TEXT_MESSAGE_END,
                messageId,
              });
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
