import { EventType } from "@ag-ui/core";
import type { ChatLLM, Message, StreamProtocolAdapter } from "@openuidev/react-ui";
import { ApiError, hermitApi } from "./api";
import { hermitEvents, type HermitEvent } from "./events";
import {
  ASSISTANT_PLACEHOLDER,
  beginTurn,
  bindRun,
  finishTurn,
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

/** Invisible marker carrying OpenUI Lang syntax so the streaming assistant
 * message (and its process chain) mounts before the first prose token.
 * HermitAssistantMessage strips it before rendering. */
const PLACEHOLDER = ASSISTANT_PLACEHOLDER;

/**
 * ChatLLM that drives Hermit's cst-webui/1 turn + SSE.
 * Prose → AG-UI TEXT_MESSAGE_*; think/tool → unified trace store
 * (rendered by HermitAssistantMessage).
 *
 * The SSE subscription is established BEFORE POST /api/turn and events are
 * buffered until the server returns run_id, then replayed in order. That
 * closes the race where the first think_delta/tool frames arrived before the
 * old post-await subscribe() call.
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
          let closed = false;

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

          const closeStream = () => {
            if (closed) return;
            closed = true;
            try {
              controller.close();
            } catch {
              /* already closed */
            }
            emitActivity("");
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
            closeStream();
          };

          if (!text) {
            fail("(empty message)");
            return;
          }

          beginTurn(messageId);

          try {
            const snap = await hermitApi.session(0);
            const p = snap.pending;
            if (p && p.type === "permission" && typeof p.id === "number") {
              window.dispatchEvent(
                new CustomEvent("hermit-permission", {
                  detail: { id: p.id, tool: p.tool, detail: p.detail },
                }),
              );
            }
          } catch {
            /* fresh connection */
          }

          /* Subscribe first, remember the pre-turn seq boundary, then POST. */
          const baselineSeq = hermitEvents().currentSeq();
          let runId: number | null = null;
          const buffered: HermitEvent[] = [];
          let ended = false;

          const accepted = (ev: HermitEvent): boolean => {
            const seq = typeof ev.seq === "number" ? ev.seq : null;
            if (seq != null && seq <= baselineSeq) return false;
            if (runId != null && ev.run_id != null) {
              if (Number(ev.run_id) !== runId) return false;
            }
            return true;
          };

          const prose = (delta: string) => {
            ensureAgui();
            pushLine(controller, enc, {
              type: EventType.TEXT_MESSAGE_CONTENT,
              messageId,
              delta,
            });
          };

          const handleEvent = (ev: HermitEvent) => {
            const type = String(ev.type || "");
            if (type === "assistant_delta" && typeof ev.text === "string") {
              prose(ev.text);
            } else if (type === "think_delta" && typeof ev.text === "string") {
              ensureMounted();
              emitActivity("思考中…");
            } else if (type === "tool") {
              ensureMounted();
              const name = String(ev.name || "tool");
              const phase = String(ev.phase || "…");
              emitActivity(`工具 ${name} · ${phase}`);
            } else if (type === "tool_result") {
              ensureMounted();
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
              finishTurn(messageId);
              ended = true;
            }
          };

          const unsub = hermitEvents().subscribe((ev) => {
            if (runId == null) {
              buffered.push(ev);
              return;
            }
            if (accepted(ev)) handleEvent(ev);
          });
          const onAbort = () => {
            void hermitApi.cancel().catch(() => {});
          };
          signal?.addEventListener("abort", onAbort);

          try {
            let resp: { ok?: boolean; run_id?: number };
            try {
              resp = await hermitApi.turn(text);
            } catch (e) {
              if (e instanceof ApiError && e.needKey) {
                try {
                  window.dispatchEvent(new Event("hermit-need-key"));
                } catch {
                  /* ignore */
                }
                fail(
                  "Hermit 需要 API key。请在本页配置，或用 --provider / --api-key 启动。",
                );
                return;
              }
              fail(e instanceof Error ? e.message : String(e));
              return;
            }

            runId =
              typeof resp?.run_id === "number" && Number.isFinite(resp.run_id)
                ? resp.run_id
                : null;
            if (runId != null) bindRun(messageId, runId);
            emitActivity("运行中…");

            /* Replay everything that arrived between subscribe and POST ack. */
            for (const ev of buffered.splice(0)) {
              if (accepted(ev)) handleEvent(ev);
            }
            buffered.length = 0;

            const deadline = Date.now() + 30 * 60 * 1000;
            while (!ended && !signal?.aborted) {
              if (Date.now() > deadline) throw new Error("turn timeout");
              await new Promise((r) => setTimeout(r, 40));
            }
            if (signal?.aborted) {
              finishTurn(messageId);
              if (aguiStarted) {
                pushLine(controller, enc, {
                  type: EventType.TEXT_MESSAGE_END,
                  messageId,
                });
              }
              closeStream();
              return;
            }
            finishTurn(messageId);
            ensureAgui();
            pushLine(controller, enc, {
              type: EventType.TEXT_MESSAGE_END,
              messageId,
            });
            closeStream();
          } catch (e) {
            if (signal?.aborted) {
              finishTurn(messageId);
              if (aguiStarted) {
                pushLine(controller, enc, {
                  type: EventType.TEXT_MESSAGE_END,
                  messageId,
                });
              }
              closeStream();
              return;
            }
            fail(e instanceof Error ? e.message : String(e));
          } finally {
            unsub();
            signal?.removeEventListener("abort", onAbort);
          }
        },
      });

      return new Response(stream, {
        headers: { "Content-Type": "application/x-ndjson" },
      });
    },
  };
}
