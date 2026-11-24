/* Transcript model.
 *
 * The server owns the truth (session.jsonl plus the event ring); this module
 * keeps a local view that both the history rebuild and the live event
 * stream write into, so a refresh shows exactly what the stream showed.
 *
 * The one rule that makes that true: a run of consecutive thinking steps and
 * tool calls becomes ONE process block, and a process block ends the moment
 * visible prose appears. Both paths below (fromHistory, applyEvent) follow
 * it, so there is no "live looks different from reload".
 */

/** @typedef {{kind:"user"|"bot"|"note"|"status"|"error"|"attach",
 *             text?:string, html?:string, note?:boolean,
 *             images?:{rel:string,name:string}[]}} Turn */

let nextId = 1;
const uid = () => "b" + nextId++;

/**
 * A process block: a run of thinking steps and tool calls.
 * steps: [{kind:"think"|"tool", text?, name?, args?, id?,
 *          phase?, out?, exit?, truncated?, done?}]
 */
export function newProcess() {
  return { kind: "proc", id: uid(), open: false, steps: [] };
}

export class Transcript {
  constructor() {
    /** @type {Array<Turn|ReturnType<typeof newProcess>>} */
    this.blocks = [];
    this.busy = false;
    this.showThinking = false;
    this.showDetails = false;
  }

  reset() {
    this.blocks = [];
  }

  /** The trailing process block, or a new one. */
  _proc() {
    const last = this.blocks[this.blocks.length - 1];
    if (last && last.kind === "proc") return last;
    const p = newProcess();
    this.blocks.push(p);
    return p;
  }

  _endingProcess() {
    const last = this.blocks[this.blocks.length - 1];
    return last && last.kind === "proc" ? last : null;
  }

  push(b) {
    this.blocks.push(b);
    return b;
  }

  /** Prose from the assistant closes the current process block. */
  pushBot(html, text) {
    const last = this.blocks[this.blocks.length - 1];
    if (last && last.kind === "bot" && last.streaming) {
      last.html = (last.html || "") + (html || "");
      last.text = (last.text || "") + (text || "");
      return last;
    }
    const b = { kind: "bot", id: uid(), html: html || "", text: text || "", streaming: true };
    this.blocks.push(b);
    return b;
  }

  /** Append a sanitized HTML chunk to the open assistant bubble. */
  appendHtml(chunk) {
    const last = this.blocks[this.blocks.length - 1];
    if (last && last.kind === "bot" && last.streaming) {
      last.html += chunk;
      return last;
    }
    const b = { kind: "bot", id: uid(), html: chunk, text: "", streaming: true };
    this.blocks.push(b);
    return b;
  }

  /** Raw text delta (used for copy/export and to know prose appeared). */
  appendText(chunk) {
    const last = this.blocks[this.blocks.length - 1];
    if (last && last.kind === "bot" && last.streaming) {
      last.text += chunk;
      return last;
    }
    const b = { kind: "bot", id: uid(), html: "", text: chunk, streaming: true };
    this.blocks.push(b);
    return b;
  }

  /** Close the streaming bubble so the next prose starts a new one. */
  endStreaming() {
    for (let i = this.blocks.length - 1; i >= 0; i--) {
      const b = this.blocks[i];
      if (b.kind === "bot" && b.streaming) {
        b.streaming = false;
        return;
      }
      if (b.kind !== "bot") break;
    }
  }

  /** Tool event: open/ready/run/progress/done. */
  toolEvent(ev) {
    const proc = this._proc();
    let step = ev.id ? proc.steps.find((s) => s.kind === "tool" && s.id === ev.id) : null;
    if (!step) {
      step = {
        kind: "tool",
        id: ev.id || uid(),
        name: ev.name || "tool",
        args: ev.args || {},
        phase: ev.phase || "run",
        out: "",
        exit: null,
        done: false,
      };
      proc.steps.push(step);
    }
    if (ev.phase) step.phase = ev.phase;
    if (ev.args) step.args = ev.args;
    if (ev.detail) step.detail = ev.detail;
    if (ev.phase === "done") step.done = true;
    return step;
  }

  toolResult(ev) {
    const proc = this._proc();
    let step = proc.steps.find((s) => s.kind === "tool" && s.id === ev.id);
    if (!step) {
      step = {
        kind: "tool",
        id: ev.id || uid(),
        name: ev.name || "tool",
        args: ev.args || {},
        phase: "done",
        out: "",
        exit: null,
        done: true,
      };
      proc.steps.push(step);
    }
    step.out = ev.out || "";
    step.exit = typeof ev.exit === "number" ? ev.exit : null;
    step.truncated = !!ev.truncated;
    step.bytes = ev.bytes;
    step.done = true;
    step.phase = "done";
    return step;
  }

  think(delta) {
    const proc = this._proc();
    const last = proc.steps[proc.steps.length - 1];
    if (last && last.kind === "think" && !last.closed) {
      last.text += delta;
      return last;
    }
    const s = { kind: "think", text: delta, closed: false };
    proc.steps.push(s);
    return s;
  }

  /** Close the current thinking step so the next think_delta starts a new one. */
  endThink() {
    const proc = this.blocks[this.blocks.length - 1];
    if (!proc || proc.kind !== "proc") return;
    const last = proc.steps[proc.steps.length - 1];
    if (last && last.kind === "think") last.closed = true;
  }

  /** Rebuild from GET /api/session. */
  fromHistory(messages) {
    this.reset();
    /** Tool calls waiting for their result, by id. */
    const pending = new Map();
    for (const m of messages || []) {
      if (!m) continue;
      if (m.note) {
        this.push({ kind: "note", id: uid(), text: m.content || m.text || "" });
        continue;
      }
      if (m.tool_result) {
        const id = m.tool_call_id || "";
        const step = id ? pending.get(id) : null;
        if (step) {
          step.out = m.out || "";
          step.exit = typeof m.exit === "number" ? m.exit : null;
          step.truncated = !!m.truncated;
          step.done = true;
          step.phase = "done";
          pending.delete(id);
        } else {
          const proc = this._proc();
          proc.steps.push({
            kind: "tool",
            id: id || uid(),
            name: m.tool_name || "tool",
            args: {},
            phase: "done",
            out: m.out || "",
            exit: typeof m.exit === "number" ? m.exit : null,
            truncated: !!m.truncated,
            done: true,
          });
        }
        continue;
      }
      if (m.role === "user") {
        this.endThink();
        this.endStreaming();
        const b = { kind: "user", id: uid(), text: m.text || m.content || "" };
        if (m.attach && m.attach.length) b.images = m.attach;
        this.push(b);
        continue;
      }
      if (m.role === "assistant") {
        if (m.reasoning) this.think(m.reasoning);
        this.endThink();
        if (m.calls && m.calls.length) {
          const proc = this._proc();
          for (const c of m.calls) {
            const step = {
              kind: "tool",
              id: c.id || uid(),
              name: c.name || "tool",
              args: c.args || {},
              phase: "run",
              out: "",
              exit: null,
              done: false,
            };
            proc.steps.push(step);
            if (c.id) pending.set(c.id, step);
          }
        }
        if (m.html) {
          this.endStreaming();
          this.push({ kind: "bot", id: uid(), html: m.html, text: m.text || "", streaming: false });
        }
      }
    }
    this.endThink();
    this.endStreaming();
  }

  /** True when there is nothing worth showing. */
  get isEmpty() {
    return this.blocks.length === 0;
  }
}
