/* DOM rendering for the transcript.
 *
 * The assistant's HTML arrives already sanitized (cst_web_md_html: tag and
 * attribute allowlist, hrefs limited to http/https/mailto/relative, images
 * to the session's own endpoint). It is therefore safe to assign to
 * innerHTML — but it is still the only place that happens, so an audit has
 * one line to look at.
 *
 * Everything else is built with createElement/textContent.
 */

const SVG_NS = "http://www.w3.org/2000/svg";

const el = (tag, cls, text) => {
  const n = document.createElement(tag);
  if (cls) n.className = cls;
  if (text !== undefined && text !== null) n.textContent = String(text);
  return n;
};

/* ── tool step ─────────────────────────────────────────────────────── */

/** The one-line summary of a call: name plus its most telling argument. */
function summarize(step) {
  const args = step.args || {};
  const pick =
    args.path || args.file || args.command || args.cmd || args.pattern ||
    args.query || args.name || args.text || "";
  const s = String(pick).replace(/\s+/g, " ").trim();
  return s.length > 96 ? s.slice(0, 96) + "…" : s;
}

const OK_ICON = "✓";
const BAD_ICON = "✕";
const RUN_ICON = "·";

/* A user bubble longer than this is clamped to a few lines with an expand
 * control. The engine inlines a skill's whole instruction file into the
 * message, so a skill turn is routinely thousands of characters. */
const LONG_PROMPT = 700;

/** Colour a diff/plain output line the way the TUI does. */
function outLine(line) {
  const span = el("span");
  if (line.startsWith("+++") || line.startsWith("---") || line.startsWith("@@")) {
    span.className = line.startsWith("@@") ? "out-hunk" : "out-meta";
  } else if (line.startsWith("+")) {
    span.className = "out-add";
  } else if (line.startsWith("-")) {
    span.className = "out-del";
  }
  span.textContent = line + "\n";
  return span;
}

function renderToolStep(step, opts) {
  const row = el("div", "proc-step");
  const icon = el("span", "step-icon", step.done ? (step.exit ? BAD_ICON : OK_ICON) : RUN_ICON);
  if (step.done) icon.dataset.ok = step.exit ? "false" : "true";
  row.append(icon);

  const main = el("div", "step-main");
  const head = el("div");
  head.append(el("span", "step-name", step.name || "tool"));
  const arg = summarize(step);
  if (arg) head.append(document.createTextNode(" "), el("span", "step-arg", arg));
  if (step.exit !== null && step.exit !== undefined) {
    const ex = el("span", "step-exit", "exit " + step.exit);
    if (step.exit) ex.dataset.bad = "true";
    head.append(ex);
  }
  if (step.detail) head.append(el("div", "step-arg", step.detail));
  main.append(head);

  if (step.out) {
    const pre = el("pre", "step-out");
    pre.hidden = !opts.details;
    const lines = step.out.split("\n");
    const cap = 400;
    for (let i = 0; i < lines.length && i < cap; i++) pre.append(outLine(lines[i]));
    if (lines.length > cap) pre.append(el("span", "out-meta", `… ${lines.length - cap} more lines\n`));
    if (step.truncated) pre.append(el("span", "out-meta", "[output truncated by the engine]\n"));
    main.append(pre);

    const toggle = el("button", "step-toggle", opts.details ? "收起输出" : "查看输出");
    toggle.type = "button";
    toggle.addEventListener("click", () => {
      pre.hidden = !pre.hidden;
      toggle.textContent = pre.hidden ? "查看输出" : "收起输出";
    });
    main.append(toggle);
  }
  row.append(main);
  return row;
}

function renderThinkStep(step, opts) {
  const row = el("div", "proc-step");
  row.append(el("span", "step-icon", "✳"));
  const main = el("div", "step-main");
  const text = el("div", "step-think", step.text || "");
  text.dataset.full = opts.thinking ? "true" : "false";
  main.append(text);
  if (!opts.thinking && (step.text || "").length > 90) {
    text.addEventListener("click", () => {
      const full = text.dataset.full === "true";
      text.dataset.full = full ? "false" : "true";
    });
    text.style.cursor = "pointer";
    text.title = "点开看完整思考";
  }
  row.append(main);
  return row;
}

/* ── process block ─────────────────────────────────────────────────── */

function procSummary(block, busy) {
  const thinks = block.steps.filter((s) => s.kind === "think").length;
  const tools = block.steps.filter((s) => s.kind === "tool").length;
  const parts = [];
  if (thinks) parts.push(`思考 ${thinks} 次`);
  if (tools) parts.push(`工具 ${tools} 次`);
  let text = parts.join(" · ");
  const running = block.steps.find((s) => s.kind === "tool" && !s.done);
  if (busy && running) {
    const arg = summarize(running);
    text = `执行 ${running.name}${arg ? " " + arg : ""}…`;
  } else if (busy && !text) {
    text = "思考中…";
  }
  return text || "过程";
}

export function renderProc(block, opts) {
  const node = el("section", "proc");
  node.dataset.open = block.open ? "true" : "false";

  const head = el("button", "proc-head");
  head.type = "button";
  head.append(el("span", "proc-caret", "▶"));
  const summary = el("span", "proc-summary");
  summary.textContent = procSummary(block, opts.busy);
  head.append(summary);
  if (opts.busy) head.append(el("span", "spin"));
  head.addEventListener("click", () => {
    block.open = !block.open;
    node.dataset.open = block.open ? "true" : "false";
    summary.textContent = procSummary(block, opts.busy);
  });

  const body = el("div", "proc-body");
  for (const step of block.steps) {
    body.append(step.kind === "think" ? renderThinkStep(step, opts) : renderToolStep(step, opts));
  }

  node.append(head, body);
  return node;
}

/* ── engine notes ─────────────────────────────────────────────────── */

/* The engine writes notes on the user's behalf (`[cst] Background jobs
 * finished: …`, the authoritative task-controls JSON). They are not what the
 * person typed, and some of them are a page of JSON, so the transcript shows
 * ONE quiet line — what happened — and the raw text only when asked for.
 * `summary` is a short human label; the body keeps the original wording. */
const NOTE_LABELS = [
  [/^\[cst\] Background jobs finished/, "后台任务完成"],
  [/^\[cst\] Current-revision jobs finished/, "本轮任务结果"],
  [/^\[cst authoritative task controls/, "任务控制状态"],
  [/^\[cst\] Plan mode is now ON/, "已进入计划模式"],
  [/^\[cst\] Plan mode is now OFF/, "已退出计划模式"],
  [/^\[cst\] Approval mode is now/, "审批模式已切换"],
  [/^\[cst\] Working mode is now/, "工作模式已切换"],
  [/^\[cst\] The git branch is now/, "分支已切换"],
  [/^\[cst\] Today's date is now/, "日期已更新"],
  /* the engine's repair prompts (src/runtime.c, src/agent_loop.c): the model
   * must act on them, the reader only needs to know one retry happened */
  [/^last action failed; verify recovery/, "上一步失败，正在复核结果"],
  [/^Earlier-revision jobs remain active/, "更早一轮的任务仍在运行"],
  [/^jobs are still running/, "任务仍在运行"],
  [/^action requires tool evidence/, "缺少工具执行记录"],
];

function noteLabel(text) {
  for (const [re, label] of NOTE_LABELS) if (re.test(text)) return label;
  /* Unknown note: its first clause, not a mid-word cut. */
  let first = text.split("\n")[0].replace(/^\[cst[^\]]*\]\s*/, "").trim();
  const cut = first.split(/;\s|。|：/)[0].trim();
  if (cut) first = cut;
  return first.length > 40 ? first.slice(0, 40) + "…" : first || "引擎提示";
}

/* Pure bookkeeping the model needs and the reader does not: the task-control
 * JSON is re-sent at the head of every turn, so showing it would put the same
 * blob in the transcript over and over. Only /details brings it back. */
const NOTE_HIDDEN = [/^\[cst authoritative task controls/];

function renderNote(block, opts) {
  const text = block.text || "";
  const node = el("div", "turn-note");
  /* A hidden note keeps its DOM node: paint()/repaintLastProc() index the
   * thread's children by block, so a block that renders nothing would shift
   * every later one. */
  if (!(opts && opts.details) && NOTE_HIDDEN.some((re) => re.test(text))) {
    node.hidden = true;
    return node;
  }
  node.dataset.open = "false";

  const head = el("button", "turn-note-head");
  head.type = "button";
  head.append(el("span", "turn-note-caret", "▸"), el("span", "turn-note-label", noteLabel(text)));
  node.append(head);

  const body = el("pre", "turn-note-body", text);
  body.hidden = true;
  node.append(body);

  head.addEventListener("click", () => {
    const open = node.dataset.open !== "true";
    node.dataset.open = open ? "true" : "false";
    body.hidden = !open;
  });
  return node;
}

/* ── turn blocks ───────────────────────────────────────────────────── */

/** Whitelist: only URLs the renderer already produced. */
function safeImgSrc(rel) {
  if (typeof rel !== "string" || !rel) return "";
  if (rel.startsWith("/api/attach/")) return rel;
  return "/api/attach/" + rel.replace(/^\/+/, "");
}

function renderAttach(images) {
  const row = el("div", "attach-row");
  for (const a of images) {
    const img = document.createElement("img");
    img.src = safeImgSrc(a.rel);
    img.alt = a.name || "附件";
    img.loading = "lazy";
    row.append(img);
  }
  return row;
}

export function renderBlock(block, opts) {
  switch (block.kind) {
    case "user": {
      const wrap = document.createDocumentFragment();
      if (block.images && block.images.length) wrap.append(renderAttach(block.images));
      const text = block.text || "";
      /* A skill turn and a pasted log both arrive as one very long prompt
       * (the engine inlines a skill's instructions into the message). Clamp
       * it so the conversation stays readable, and let the reader expand it.
       * The same rule runs for the history rebuild, so a reload looks the
       * same as the live stream. */
      if (text.length > LONG_PROMPT) {
        const n = el("div", "turn-user");
        n.dataset.clamped = "true";
        n.append(el("span", "turn-user-text", text));
        const toggle = el("button", "turn-user-more", "展开全文");
        toggle.type = "button";
        toggle.addEventListener("click", () => {
          const open = n.dataset.clamped !== "true";
          n.dataset.clamped = open ? "true" : "false";
          toggle.textContent = open ? "展开全文" : "收起";
        });
        n.append(toggle);
        wrap.append(n);
        return wrap;
      }
      wrap.append(el("div", "turn-user", text));
      return wrap;
    }
    case "note":
      return renderNote(block, opts);
    case "bot": {
      const n = el("div", "turn-bot");
      /* The only innerHTML in the client: input is html the engine
       * sanitized in cst_web_md_html (tag/attr allowlist, scheme-limited
       * hrefs, session-only images). Nothing else may take this path. */
      n.innerHTML = block.html || "";
      return n;
    }
    case "proc":
      return renderProc(block, opts);
    case "status":
      return el("div", "turn-status", block.text || "");
    case "error": {
      const n = el("div", "turn-error");
      n.textContent = (block.kind_ ? block.kind_ + ": " : "") + (block.text || "");
      return n;
    }
    default:
      return document.createDocumentFragment();
  }
}

export { el, SVG_NS };
