/* Hermit web client — the wiring.
 *
 * One rule shapes this file: the event stream is the source of truth for
 * everything that happens while the page is open, and GET /api/session
 * rebuilds the same view after a reload. Both write into the same
 * Transcript model (model.js), so the two paths cannot drift.
 */

import { api, isNative, openEventStream } from "./api.js";
import { Transcript } from "./model.js";
import { renderBlock, el } from "./render.js";
import { commands, matchCommands, commandPrefix, parseCommand }
  from "./commands.js";
import { createTerm, decodeB64 } from "./term.js";

const $ = (id) => document.getElementById(id);

const dom = {
  thread: $("thread"),
  empty: $("empty"),
  input: $("input"),
  send: $("send"),
  sessionFilter: $("session-filter"),
  railSearch: $("rail-search"),
  wsTree: $("ws-tree"),
  wsAdd: $("ws-add"),
  wsSearchToggle: $("ws-search-toggle"),
  topbarTitle: $("topbar-title"),
  topbarMeta: $("topbar-meta"),
  topbarWs: $("topbar-ws"),
  sandboxChip: $("sandbox-chip"),
  approvalChip: $("approval-chip"),
  seatPlan: $("seat-plan"),
  seatMode: $("seat-mode"),
  seatCtx: $("seat-ctx"),
  seatModel: $("seat-model"),
  pulseStrip: $("pulse-strip"),
  pulseBits: $("pulse-bits"),
  hintApproval: $("hint-approval"),
  connDot: $("conn-dot"),
  connText: $("conn-text"),
  hintStatus: $("hint-status"),
  todo: $("todo"),
  ctxFill: $("ctx-fill"),
  ctxUsed: $("ctx-used"),
  cacheHit: $("cache-hit"),
  turnCost: $("turn-cost"),
  filesSec: $("files-sec"),
  files: $("files"),
  forgeSec: $("forge-sec"),
  forgeMeta: $("forge-meta"),
  forgeApps: $("forge-apps"),
  forgeOpen: $("forge-open"),
  layer: $("layer"),
  sheetTitle: $("sheet-title"),
  sheetTool: $("sheet-tool"),
  sheetPreview: $("sheet-preview"),
  sheetBody: $("sheet-body"),
  sheetActions: $("sheet-actions"),
  sheetTimer: $("sheet-timer"),
  pendingImages: $("pending-images"),
  lightbox: $("lightbox"),
  lightboxImg: $("lightbox-img"),
  panelBtn: $("panel-btn"),
  panelClose: $("panel-close"),
  railOpen: $("rail-open"),
  railClose: $("rail-close"),
  newSession: $("new-session"),
  themeBtn: $("theme-btn"),
  slash: $("slash-menu"),
  actions: $("msg-actions"),
  palette: $("palette"),
  fileInput: $("file-input"),
  attachBtn: $("attach-btn"),
  skillChip: $("pending-skill"),
  skillName: $("pending-skill-name"),
  skillOff: $("pending-skill-off"),
  moreBtn: $("more-btn"),
  moreMenu: $("more-menu"),
  termBtn: $("term-btn"),
  ptyLayer: $("pty-layer"),
  ptyBody: $("pty-body"),
  ptyShell: $("pty-shell"),
  ptyClose: $("pty-close"),
  ptyRestart: $("pty-restart"),
};

const state = {
  snapshot: null,
  /* The session the transcript on screen was built from; a `state` event
   * naming another one means someone else switched it. */
  viewSession: null,
  sessions: [],
  filter: "",
  busy: false,
  pending: null, // {kind:"permission"|"ask", id, timeout, timer}
  autoScroll: true,
  showThinking: false,
  showDetails: false,
  stickBottom: true,
  /* a skill picked from /extensions: the next message is its task */
  pendingSkill: null,
  /* workspace git changes for the pulse strip / panel file list */
  fileCount: 0,
  filePaths: [],
  fileRows: [],
  lastDiff: null,
  /* Interactive PTY (WebView VT). Hermit owns the master; lazybox on slave. */
  pty: { id: null, term: null, shell: "", opening: false },
  /* Ignore double-clicks while Plan/Build POST is in flight. */
  planToggleBusy: false,
};

const tr = new Transcript();

/** The composer's single action button is → (send) or ■ (stop); the two are
 *  states of one control, so the label, icon and title always agree. */
function setSendMode(mode) {
  const stop = mode === "stop";
  const next = dom.send.dataset.mode === (stop ? "stop" : "send");
  if (next) return;
  dom.send.dataset.mode = stop ? "stop" : "send";
  dom.send.title = stop ? "停止 (Esc)" : "发送 (Enter)";
  dom.send.setAttribute("aria-label", stop ? "停止" : "发送");
}

/* ── theme & layout (persisted) ───────────────────────────────────── */

function pref(key, fallback) {
  try {
    const v = localStorage.getItem(key);
    return v === null ? fallback : v;
  } catch {
    return fallback;
  }
}

function setPref(key, value) {
  try {
    localStorage.setItem(key, value);
  } catch {
    /* private mode */
  }
}

function applyTheme(theme) {
  document.documentElement.dataset.miuixTheme = theme;
  setPref("hermit-theme", theme);
  /* The button shows the mode it switches TO, so its label flips with it. */
  const next = theme === "light" ? "深色" : "浅色";
  if (dom.themeBtn) {
    dom.themeBtn.title = "切换到" + next + "主题";
    dom.themeBtn.setAttribute("aria-label", "切换到" + next + "主题");
  }
}

function toggleTheme() {
  const cur = document.documentElement.dataset.miuixTheme === "light" ? "light" : "dark";
  applyTheme(cur === "dark" ? "light" : "dark");
}

/* ── transcript painting ──────────────────────────────────────────── */

const opts = () => ({ busy: state.busy, thinking: state.showThinking, details: state.showDetails });

/* A block does not always paint exactly one DOM child: a user message with
 * attachments is a fragment (attachment row + bubble). Addressing nodes by
 * block index (dom.thread.children[i]) therefore replaced the wrong node as
 * soon as one such block was in the thread -- the next tool update landed on
 * the previous message and the answer bubble disappeared until a full paint.
 * Every top-level node remembers the block it came from instead. */
const nodeBlock = new WeakMap();
function markBlock(node, b) {
  if (!node || !b) return;
  if (node.nodeType === 11) {
    for (const n of node.childNodes) nodeBlock.set(n, b);
  } else {
    nodeBlock.set(node, b);
  }
}

/** Replace every DOM node of `b` with `next`. False when the block is not on
 *  screen yet (the caller then repaints). */
function replaceBlockNodes(b, next) {
  const old = [];
  for (const n of dom.thread.children) if (nodeBlock.get(n) === b) old.push(n);
  if (!old.length) return false;
  const fresh = next.nodeType === 11 ? [...next.childNodes] : [next];
  markBlock(next, b); /* before the nodes move out of the fragment */
  for (const n of fresh) old[0].before(n);
  for (const n of old) n.remove();
  if (b.kind === "bot" && next.nodeType !== 11) settleStream(b, next);
  return true;
}

/* ── streaming HTML ─────────────────────────────────────────────────
 *
 * A chunk arrives as sanitized HTML that is usually one tag or one text run
 * (sashidown flushes as it parses), so it rarely ends on an element
 * boundary: `<ul>`, `<li>`, `alpha`, `</li>`, … Re-parsing the whole bubble
 * for each of those was O(n²) per turn and threw away whatever the reader had
 * selected. Complete top-level nodes are appended as they arrive; the one
 * unfinished element at the end is re-rendered from its own start, so the
 * tree stays correct without touching the settled part. */

const VOID_TAGS = new Set([
  "area", "base", "br", "col", "embed", "hr", "img", "input",
  "link", "meta", "param", "source", "track", "wbr",
]);
const TAG_RE = /<(\/?)([a-zA-Z][\w:-]*)((?:'[^']*'|"[^"]*"|[^>"'])*)>/g;

/** Nesting left by `html` when it starts at `depth`, and the offset where the
 *  last still-open top-level element begins (-1 when the fragment closes
 *  everything it opened). */
function scanTags(html, depth) {
  let d = depth;
  let tail = -1;
  let tags = 0;
  TAG_RE.lastIndex = 0;
  for (let m; (m = TAG_RE.exec(html)); ) {
    tags++;
    if (VOID_TAGS.has(m[2].toLowerCase())) continue;
    if (m[1]) {
      if (d > 0) d--;
      continue;
    }
    if (/\/\s*$/.test(m[3])) continue; /* self-closing */
    if (d === 0) tail = m.index;
    d++;
  }
  return { depth: d, tail: d > 0 ? tail : -1, tags };
}

/** Record where the unfinished element of a freshly rendered block starts. */
function settleStream(b, node) {
  const r = scanTags(b.html || "", 0);
  b.depth = r.depth;
  b.tailStart = r.tail >= 0 ? r.tail : 0;
  b.tailNode = r.tail >= 0 ? node.lastChild : null;
  b.tailElem = r.tail >= 0 ? openTail(node) : null;
}

/** The deepest element on the last branch: while the tail is open, that is
 *  the element the next text belongs to. */
function openTail(node) {
  let el = node;
  while (el.lastElementChild) el = el.lastElementChild;
  return el;
}

/** Re-render the unfinished tail of `b` inside `node`. */
function repaintTail(b, node) {
  for (let n = b.tailNode; n && n.parentNode === node; ) {
    const next = n.nextSibling;
    n.remove();
    n = next;
  }
  b.tailNode = null;
  b.tailElem = null;
  const tpl = document.createElement("template");
  tpl.innerHTML = (b.html || "").slice(b.tailStart || 0);
  /* The nodes are the engine's sanitized HTML: the same innerHTML path
   * renderBlock() takes, just for one element instead of the whole bubble. */
  const first = tpl.content.firstChild;
  node.append(tpl.content);
  if (b.depth > 0) {
    b.tailNode = first;
    b.tailElem = openTail(node);
  }
}

function streamHtml(b, node, chunk) {
  const start = (b.html || "").length;
  b.html = (b.html || "") + chunk;
  if (!b.depth) {
    const r = scanTags(chunk, 0);
    if (r.depth === 0) {
      node.insertAdjacentHTML("beforeend", chunk);
      b.tailNode = null;
      b.tailElem = null;
      return;
    }
    b.depth = r.depth;
    b.tailStart = start + r.tail;
    b.tailNode = null;
  } else {
    const r = scanTags(chunk, b.depth);
    b.depth = r.depth;
    if (r.tags === 0 && b.tailElem) {
      /* Pure text inside the element that is still being written: it can be
       * appended where it belongs, so the element (and any selection the
       * reader made in it) is not replaced for every token. */
      b.tailElem.append(document.createTextNode(chunk));
      return;
    }
  }
  repaintTail(b, node);
}

/** The node a block is currently painted as, or null when it is not on
 *  screen (the caller then repaints). */
function nodeOf(b) {
  for (const n of dom.thread.children) if (nodeBlock.get(n) === b) return n;
  return null;
}

/** Repaint the whole thread (history rebuild, or a state change that
 *  affects every block). Cheap enough for a few hundred blocks. `stick`
 *  forces the view to the bottom; without it a reader who scrolled up stays
 *  where they are, because turn_end, /details and /thinking all come here. */
function paint(stick) {
  const frag = document.createDocumentFragment();
  for (const b of tr.blocks) {
    try {
      const node = renderBlock(b, opts());
      markBlock(node, b);
      if (b.kind === "bot" && node.nodeType !== 11) settleStream(b, node);
      frag.append(node);
    } catch (e) {
      console.error("render", b, e);
    }
  }
  dom.thread.replaceChildren(frag);
  dom.empty.hidden = tr.blocks.length > 0;
  /* The action bar lives inside the last answer, so a full repaint has to
   * put it back (the streaming path drops it too, since it rewrites the
   * bubble's tail). */
  parkActionsOnLast();
  if (stick) scrollToBottom(true);
  else scrollToBottom();
}

/** Append one block without touching the rest (the streaming path). */
function appendBlock(b) {
  const node = renderBlock(b, opts());
  markBlock(node, b);
  if (b.kind === "bot" && node.nodeType !== 11) settleStream(b, node);
  dom.thread.append(node);
  dom.empty.hidden = true;
  if (state.stickBottom) scrollToBottom();
  return node;
}

/** Replace a single block's node in place, preserving scroll position. */
function repaintBlock(index) {
  const b = tr.blocks[index];
  if (!b) return;
  if (!replaceBlockNodes(b, renderBlock(b, opts()))) paint();
}

function scrollToBottom(force) {
  if (!force && !state.stickBottom) return;
  const t = dom.thread;
  t.scrollTop = t.scrollHeight;
}

dom.thread.addEventListener("scroll", () => {
  const t = dom.thread;
  state.stickBottom = t.scrollHeight - t.scrollTop - t.clientHeight < 80;
});

/* ── state → chrome ───────────────────────────────────────────────── */

function fmtTokens(n) {
  if (!Number.isFinite(n) || n <= 0) return "—";
  if (n < 1000) return String(n);
  if (n < 1e6) return (n / 1000).toFixed(n < 1e4 ? 1 : 0) + "k";
  return (n / 1e6).toFixed(2) + "M";
}

/** One instrument chip for the topbar (Plan/Build, mode, model, busy). */
function gaugeEl(kind, label, withDot, clickable) {
  const g = el(clickable ? "button" : "span", "gauge");
  if (clickable) g.type = "button";
  g.dataset.kind = kind;
  if (clickable) g.dataset.clickable = "true";
  if (withDot) g.append(el("span", "gauge-dot"));
  g.append(document.createTextNode(label));
  return g;
}

function fmtCost(u) {
  if (!u || !u.priced) return "—";
  const c = Number(u.cost) || 0;
  if (c <= 0) return "—";
  return (u.currency || "$") + c.toFixed(4);
}

/** True when `s` is a real /api/state (or SSE state) payload, not a bare ACK. */
function looksLikeState(s) {
  if (!s || typeof s !== "object") return false;
  /* POST /api/config replies with {ok:true[, warning]} — never a snapshot.
   * Applying that used to wipe plan_mode and flash Build until SSE arrived. */
  if (s.ok === true &&
      s.plan_mode === undefined &&
      s.session === undefined &&
      s.provider === undefined &&
      s.status_busy === undefined) {
    return false;
  }
  return true;
}

function applyState(s) {
  if (!looksLikeState(s)) return;
  state.snapshot = s;
  state.busy = !!s.status_busy;
  state.showThinking = !!s.show_thinking;

  const title = sessionTitle(s.session);
  dom.topbarTitle.textContent = title || "Hermit";
  document.title = title ? title + " — Hermit" : "Hermit";

  /* Gauges: Plan|Build · mode · model · busy — clickable where it matters. */
  const gauges = document.createDocumentFragment();
  const planBuild = s.plan_mode ? "Plan" : "Build";
  gauges.append(gaugeEl(s.plan_mode ? "plan" : "build", planBuild, true, true));
  if (s.mode) gauges.append(gaugeEl("mode", String(s.mode), false, true));
  if (s.model) gauges.append(gaugeEl("model", String(s.model), false, true));
  if (state.busy) gauges.append(gaugeEl("busy", "运行中", true, false));
  dom.topbarMeta.replaceChildren(gauges);
  dom.topbarMeta.title = [s.provider, s.model, s.mode, s.workspace, s.tool_profile]
    .filter(Boolean).join("\n");
  if (dom.topbarWs) {
    const ws = s.workspace ? shortPath(s.workspace) : "";
    dom.topbarWs.textContent = ws;
    dom.topbarWs.hidden = !ws;
    dom.topbarWs.title = s.workspace || "";
  }
  paintWorkspaceTree();

  paintSandboxChip(s.sandbox);
  paintComposerSeats(s);
  dom.approvalChip.textContent = s.approval || "auto";
  dom.approvalChip.dataset.mode = s.approval || "auto";
  dom.approvalChip.title = approvalTitle(s.approval || "auto");
  if (dom.hintApproval) dom.hintApproval.textContent = s.approval || "auto";

  /* todo list */
  const todos = (s.todo || "").split("\n").map((x) => x.trim()).filter(Boolean);
  if (todos.length) {
    const frag = document.createDocumentFragment();
    for (const line of todos) {
      const done = /^\[?[x✓]\]?/i.test(line) || line.startsWith("✓");
      const item = el("div", "todo-item");
      item.dataset.done = done ? "true" : "false";
      item.append(el("span", "todo-box", done ? "✓" : "○"), el("span", null, line.replace(/^\[?[ x✓]\]?\s*/i, "")));
      frag.append(item);
    }
    dom.todo.replaceChildren(frag);
  } else {
    dom.todo.replaceChildren(el("span", "faint", "没有进行中的任务"));
  }

  /* context meter */
  const used = Number(s.context_tokens) || 0;
  const limit = (s.model_info && Number(s.model_info.context)) || 0;
  const pct = limit > 0 ? Math.min(100, (used / limit) * 100) : 0;
  dom.ctxFill.style.width = (limit > 0 ? Math.max(pct, used > 0 ? 1.5 : 0) : 0) + "%";
  dom.ctxFill.dataset.warn = pct >= 60 && pct < 80 ? "true" : "false";
  dom.ctxFill.dataset.bad = pct >= 80 ? "true" : "false";
  dom.ctxUsed.textContent = limit > 0 ? `${fmtTokens(used)} / ${fmtTokens(limit)}` : fmtTokens(used);

  const u = s.turn_usage || s.usage;
  if (u && Number(u.prompt_tokens) > 0) {
    const hit = Number(u.cached_tokens) || 0;
    const miss = Number(u.cache_miss_tokens) || 0;
    dom.cacheHit.textContent = hit + miss > 0 ? Math.round((hit / (hit + miss)) * 100) + "%" : "—";
  } else {
    dom.cacheHit.textContent = "—";
  }
  dom.turnCost.textContent = fmtCost(u);

  /* composer: one button, two states (→ send / ■ stop) */
  setSendMode(state.busy ? "stop" : "send");
  dom.hintStatus.textContent = state.busy ? "运行中…" : s.plan_mode ? "计划模式" : "就绪";

  syncLayout();
  paintPulseStrip();

  if (!state.pending) paintApprovalChip();
}

function paintSandboxChip(sb) {
  if (!dom.sandboxChip) return;
  if (!sb || !sb.kind) {
    dom.sandboxChip.textContent = "沙箱 —";
    dom.sandboxChip.dataset.active = "false";
    dom.sandboxChip.title = "沙箱状态未知 · 点开运行设置";
    return;
  }
  const on = !!sb.active;
  dom.sandboxChip.dataset.active = on ? "true" : "false";
  dom.sandboxChip.textContent = on ? sb.kind : "无沙箱";
  const bits = [
    on ? "已启用：" + sb.kind : "未启用（" + sb.kind + "）",
    sb.labels || "",
    "点开运行设置",
  ].filter(Boolean);
  dom.sandboxChip.title = bits.join(" · ");
}

/** Composer seat row mirrors Harness input seats (Plan / mode / model / ctx). */
function paintComposerSeats(s) {
  if (dom.seatPlan) {
    const plan = !!s.plan_mode;
    dom.seatPlan.dataset.plan = plan ? "true" : "false";
    dom.seatPlan.title = plan
      ? "计划模式（只读）· 点 Build 切回"
      : "构建模式 · 点 Plan 进入只读计划";
    for (const btn of dom.seatPlan.querySelectorAll(".seat-seg-opt")) {
      const isPlan = btn.dataset.value === "plan";
      btn.setAttribute("aria-pressed", isPlan === plan ? "true" : "false");
    }
  }
  if (dom.seatMode) {
    const mode = s.mode || "coding";
    dom.seatMode.textContent = mode;
    dom.seatMode.title = "工作模式：" + mode + " · 点按切换";
  }
  if (dom.seatModel) {
    const model = s.model || "模型";
    dom.seatModel.textContent = model;
    dom.seatModel.title = [s.provider, s.model].filter(Boolean).join(" · ") + " · 点按切换";
  }
  if (dom.seatCtx) {
    const used = Number(s.context_tokens) || 0;
    const limit = (s.model_info && Number(s.model_info.context)) || 0;
    const pct = limit > 0 ? Math.min(100, Math.round((used / limit) * 100)) : 0;
    dom.seatCtx.textContent = limit > 0 ? pct + "%" : "ctx";
    dom.seatCtx.dataset.warn = pct >= 60 && pct < 80 ? "true" : "false";
    dom.seatCtx.dataset.bad = pct >= 80 ? "true" : "false";
    dom.seatCtx.title = limit > 0
      ? `上下文已用 ${fmtTokens(used)} / ${fmtTokens(limit)}（${pct}%）· 点开本轮动态`
      : "上下文占用 · 点开本轮动态";
  }
}

/** Open-todo count from the engine's todo string. */
function countOpenTodos(todo) {
  const lines = (todo || "").split("\n").map((x) => x.trim()).filter(Boolean);
  let open = 0;
  for (const line of lines) {
    const done = /^\[?[x✓]\]?/i.test(line) || line.startsWith("✓");
    if (!done) open++;
  }
  return { open, total: lines.length };
}

/** Single-line instrument when the right panel is collapsed. */
function paintPulseStrip() {
  if (!dom.pulseStrip || !dom.pulseBits) return;
  const h = document.documentElement;
  const panelShown = widePanel()
    ? !h.classList.contains("no-panel")
    : h.classList.contains("panel-open");
  if (panelShown) {
    dom.pulseStrip.hidden = true;
    return;
  }
  dom.pulseStrip.hidden = false;
  const s = state.snapshot || {};
  const { open, total } = countOpenTodos(s.todo);
  const bits = [];
  if (state.busy) bits.push("运行中");
  else if (s.plan_mode) bits.push("计划");
  if (total) bits.push(open ? open + " 待办" : total + " 已完成");
  else bits.push("无待办");
  bits.push(state.fileCount ? state.fileCount + " 改动" : "无改动");
  const used = Number(s.context_tokens) || 0;
  const limit = (s.model_info && Number(s.model_info.context)) || 0;
  if (limit > 0) bits.push(Math.round((used / limit) * 100) + "% ctx");
  dom.pulseBits.textContent = bits.join(" · ");
}

function paintApprovalChip() {
  const s = state.snapshot;
  if (!s) return;
}

function sessionTitle(id) {
  if (!id) return "";
  const row = state.sessions.find((x) => x.id === id);
  return row ? row.title || "(未命名)" : "";
}

/* ── sessions ─────────────────────────────────────────────────────── */

/* /api/sessions reports mtime in seconds since the epoch (it comes straight
 * from stat(2)); arithmetic here is in ms, so convert at the door. */
function timeAgo(seconds) {
  if (!seconds) return "";
  const d = Date.now() - seconds * 1000;
  if (d < 60e3) return "刚刚";
  if (d < 3600e3) return Math.floor(d / 60e3) + " 分钟前";
  if (d < 86400e3) return Math.floor(d / 3600e3) + " 小时前";
  if (d < 30 * 86400e3) return Math.floor(d / 86400e3) + " 天前";
  return new Date(seconds * 1000).toLocaleDateString("zh-CN");
}

function timeAgoShort(seconds) {
  if (!seconds) return "";
  const d = Date.now() - seconds * 1000;
  if (d < 60e3) return "刚刚";
  if (d < 3600e3) return Math.floor(d / 60e3) + "分钟";
  if (d < 86400e3) return Math.floor(d / 3600e3) + "小时";
  if (d < 30 * 86400e3) return Math.floor(d / 86400e3) + "天";
  return new Date(seconds * 1000).toLocaleDateString("zh-CN");
}

/** Compact session rows for the tree (DSH density: title + right-aligned age). */
function paintSessions() {
  paintWorkspaceTree();
}

/* One small popover, anchored to whatever opened it. Used by the session
 * rows; the top bar's ⋯ menu is static markup because its items are fixed. */
let rowMenu = null;

function closeRowMenu() {
  if (rowMenu) rowMenu.remove();
  rowMenu = null;
}

function openRowMenu(anchor, items) {
  closeRowMenu();
  const menu = el("div", "menu");
  menu.setAttribute("role", "menu");
  for (const [label, run, cls] of items) {
    const b = el("button", cls === "danger" ? "danger" : null, label);
    b.type = "button";
    b.setAttribute("role", "menuitem");
    b.addEventListener("click", () => {
      closeRowMenu();
      run();
    });
    menu.append(b);
  }
  document.body.append(menu);
  rowMenu = menu;
  const r = anchor.getBoundingClientRect();
  const w = menu.offsetWidth;
  const h = menu.offsetHeight;
  const left = Math.max(8, Math.min(r.left, window.innerWidth - w - 8));
  /* open downward unless that would fall off the bottom */
  const top = r.bottom + h + 8 > window.innerHeight ? r.top - h - 6 : r.bottom + 6;
  menu.style.left = left + "px";
  menu.style.top = Math.max(8, top) + "px";
  menu.querySelector("button").focus();
}

document.addEventListener("click", (e) => {
  if (rowMenu && !e.target.closest(".menu")) closeRowMenu();
});

async function deleteSession(s) {
  const ok = await confirmSheet(
    "删除会话",
    `「${s.title || "(未命名)"}」会从磁盘上删掉，无法恢复。`,
    "删除",
  );
  if (!ok) return;
  try {
    await api.deleteSession(s.id);
    toast("已删除");
    await loadSessions();
    if (state.snapshot && state.snapshot.session === s.id) await resync();
  } catch (e) {
    toast("删除失败：" + e.message);
  }
}

async function loadSessions() {
  try {
    const r = await api.sessions();
    state.sessions = (r && r.sessions) || [];
    const ws = state.snapshot && state.snapshot.workspace;
    if (ws) cacheSessionsForWorkspace(ws, state.sessions);
    paintWorkspaceTree();
    applyState(state.snapshot);
  } catch (e) {
    console.warn("sessions", e);
  }
}

async function switchSession(id) {
  if (!id || (state.snapshot && id === state.snapshot.session)) {
    closeDrawers();
    enterSessionFocus(id);
    return;
  }
  try {
    await api.switchSession(id);
    await loadSessions();
    await resync();
    closeDrawers();
    enterSessionFocus(id);
  } catch (e) {
    toast("切换会话失败：" + e.message);
  }
}

async function newSession() {
  try {
    await api.newSession();
    tr.reset();
    state.viewSession = null;
    state.busy = false;
    paint(true);
    await resync(); /* the new session's id, and any question still open */
    await loadSessions();
    closeDrawers();
    dom.input.focus();
  } catch (e) {
    toast("新建会话失败：" + e.message);
  }
}

async function renameSession(s) {
  const title = await promptSheet("重命名会话", { value: s.title || "", placeholder: "会话标题" });
  if (title === null) return;
  try {
    await api.renameSession(s.id, title);
    await loadSessions();
  } catch (e) {
    toast("重命名失败：" + e.message);
  }
}

/* ── snapshot ─────────────────────────────────────────────────────────
 *
 * The transcript is only ever built from a snapshot plus the events that
 * follow it. Neither half is enough on its own: the event ring starts where
 * the page connected (a refresh mid-turn would show the answer from its
 * middle, with no question above it), and history alone has no streaming
 * answer and no open permission sheet. So one function takes the snapshot,
 * renders it — running turn included — and then replays only the events the
 * snapshot does not already contain, judged by its `seq`.
 */

const sync = { active: false, again: false, buf: [] };

function applySnapshot(r) {
  tr.fromHistory((r && r.messages) || []);
  state.viewSession = (r && r.session) || state.viewSession;
  const live = (r && r.live) || null;
  if (live && live.prompt) {
    /* The engine announces a turn before it appends the user message, so the
     * snapshot can be busy with the prompt still missing from the history;
     * when it did make it, the same words are already the last thing the user
     * said and a second bubble would be a duplicate. */
    let last = null;
    for (let i = tr.blocks.length - 1; i >= 0 && !last; i--) {
      if (tr.blocks[i].kind === "user") last = tr.blocks[i];
    }
    if (!last || last.text !== live.prompt) {
      tr.push({ kind: "user", id: "u" + Date.now(), text: live.prompt });
    }
  }
  if (live && live.html) tr.pushBot(live.html, "");
  state.busy = !!(r && r.busy);
  setSendMode(state.busy ? "stop" : "send");
  paint(true);
  parkActionsOnLast();
}

/** Take a snapshot of the session and continue from it. */
async function resync() {
  if (sync.active) {
    sync.again = true;
    return;
  }
  sync.active = true;
  for (;;) {
    sync.again = false;
    sync.buf = [];
    let r = null;
    try {
      r = await api.session(0);
    } catch (e) {
      toast("读取会话失败：" + e.message);
      break;
    }
    applySnapshot(r);
    const seq = Number(r && r.seq) || 0;
    const buf = sync.buf;
    sync.buf = [];
    /* Stop buffering before the replay: a handler may ask for another
     * snapshot, and that one must be able to start right away. */
    sync.active = false;
    /* A question that is still open survived the snapshot: reopen it unless
     * the sheet is already showing that one (a second open would restart the
     * countdown). */
    if (r && r.pending && !(state.pending && state.pending.id === r.pending.id))
      handleEvent(r.pending);
    for (const ev of buf) {
      if (typeof ev.seq === "number" && ev.seq <= seq) continue;
      handleEvent(ev);
    }
    if (!sync.again) break;
    sync.active = true;
  }
  sync.active = false;
  sync.buf = [];
}

/* ── event stream ─────────────────────────────────────────────────── */

function setConn(state_) {
  dom.connDot.dataset.state = state_;
  dom.connText.textContent =
    state_ === "open" ? "已连接" : state_ === "retry" ? "重连中…" : "离线";
}

function handleEvent(ev) {
  if (sync.active) {
    /* Buffered until the snapshot it must be applied on top of has arrived. */
    sync.buf.push(ev);
    return;
  }
  switch (ev.type) {
    case "state": {
      const shown = state.viewSession;
      applyState(ev);
      paintSessions();
      /* The TUI (or another page) can switch sessions under us. Without this
       * the shell would follow while the transcript kept the old session, and
       * the next delta would be appended to it. */
      if (shown && ev.session && ev.session !== shown) resync();
      break;
    }

    case "status":
      dom.hintStatus.textContent = ev.message || "";
      break;

    case "turn_begin":
      tr.endStreaming();
      tr.endThink();
      tr.push({ kind: "user", id: "u" + Date.now(), text: ev.text || "" });
      state.busy = true;
      setSendMode("stop");
      state.stickBottom = true; /* the user just sent it */
      paint(true);
      break;

    case "assistant_html": {
      const last = tr.blocks[tr.blocks.length - 1];
      if (last && last.kind === "bot" && last.streaming) {
        const node = nodeOf(last);
        if (node && node.classList.contains("turn-bot")) {
          streamHtml(last, node, ev.text || "");
          if (state.stickBottom) scrollToBottom();
        } else {
          last.html += ev.text || "";
          paint();
        }
      } else {
        tr.appendHtml(ev.text || "");
        appendBlock(tr.blocks[tr.blocks.length - 1]);
      }
      break;
    }

    case "assistant_delta": {
      const last = tr.blocks[tr.blocks.length - 1];
      if (last && last.kind === "bot" && last.streaming) last.text += ev.text || "";
      else tr.appendText(ev.text || "");
      break;
    }

    case "think_delta":
      tr.think(ev.text || "");
      repaintLastProc();
      break;

    case "tool": {
      tr.endStreaming();
      tr.toolEvent(ev);
      repaintLastProc();
      break;
    }

    case "tool_result": {
      tr.toolResult(ev);
      repaintLastProc();
      break;
    }

    case "todo":
      if (state.snapshot) state.snapshot.todo = ev.text || "";
      applyState(state.snapshot);
      break;

    case "permission":
      openPermission(ev);
      break;

    case "permission_done":
      if (state.pending && state.pending.id === ev.id) closeSheet();
      break;

    case "ask_user":
      openQuestion(ev);
      break;

    case "session":
      loadSessions();
      break;

    case "resync":
      /* The stream lost the cursor: only a snapshot can rebuild the thread. */
      resync();
      break;

    case "pty_out":
      if (state.pty.id && ev.id === state.pty.id && state.pty.term)
        state.pty.term.feed(decodeB64(ev.data || ""));
      break;

    case "pty_exit":
      if (state.pty.id && ev.id === state.pty.id) {
        state.pty.id = null;
        if (state.pty.term)
          state.pty.term.feed("\r\n[shell 已退出" +
            (ev.exit_code != null ? " · " + ev.exit_code : "") + "]\r\n");
        if (dom.ptyShell) dom.ptyShell.textContent = "已退出";
      }
      break;

    case "turn_end": {
      tr.endThink();
      tr.endStreaming();
      state.busy = false;
      setSendMode("send");
      dom.hintStatus.textContent = ev.rc ? "失败" : "就绪";
      if (ev.error) {
        tr.push({ kind: "error", id: "e" + Date.now(), text: ev.error });
      }
      paint();
      parkActionsOnLast();
      refreshFileList({ afterTurn: true });
      break;
    }

    case "error":
      tr.push({ kind: "error", id: "e" + Date.now(), text: ev.message || ev.kind || "错误" });
      appendBlock(tr.blocks[tr.blocks.length - 1]);
      break;

    default:
      break;
  }
}

function repaintLastProc() {
  let i = tr.blocks.length - 1;
  while (i >= 0 && tr.blocks[i].kind !== "proc") i--;
  if (i < 0) return paint();
  const b = tr.blocks[i];
  if (!replaceBlockNodes(b, renderBlock(b, opts()))) return paint();
  if (state.stickBottom) scrollToBottom();
}

/* ── permission & question sheets ─────────────────────────────────── */

function closeSheet() {
  /* The permission countdown re-arms itself through state.pending: without
   * clearing it here the timer survives the sheet, throws on the null and, if
   * another sheet opened meanwhile, writes its countdown into that one. */
  if (state.pending && state.pending.timer) clearTimeout(state.pending.timer);
  state.pending = null;
  dom.layer.hidden = true;
  dom.sheetPreview.hidden = true;
  dom.sheetPreview.textContent = "";
  dom.sheetTimer.hidden = true;
  dom.sheetActions.replaceChildren();
  dom.sheetBody.textContent = "";
  dom.sheetTool.textContent = "";
}

function startTimer(seconds) {
  if (!seconds) {
    dom.sheetTimer.hidden = true;
    return;
  }
  dom.sheetTimer.hidden = false;
  const deadline = Date.now() + seconds * 1000;
  const tick = () => {
    if (!state.pending) return; /* the sheet closed under us */
    const left = Math.max(0, Math.ceil((deadline - Date.now()) / 1000));
    dom.sheetTimer.textContent = `${left} 秒后按拒绝处理`;
    if (left <= 0) {
      dom.sheetTimer.hidden = true;
      return;
    }
    state.pending.timer = setTimeout(tick, 1000);
  };
  tick();
}

function openPermission(ev) {
  if (state.pending && state.pending.timer) clearTimeout(state.pending.timer);
  state.pending = { kind: "permission", id: ev.id, timeout: ev.timeout };
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = ev.sandbox ? "沙箱可能挡住了" : "需要确认";
  dom.sheetTool.textContent = ev.tool || "";
  dom.sheetBody.textContent = ev.detail || "";
  if (ev.preview) {
    dom.sheetPreview.hidden = false;
    dom.sheetPreview.textContent = ev.preview;
  } else {
    dom.sheetPreview.hidden = true;
  }
  const actions = [
    ["允许一次", 1, ""],
    ["总是允许此工具", 2, "ghost"],
    [ev.tool === "run_shell" ? "总是允许此前缀" : "总是允许", 3, "ghost"],
    ["拒绝", 0, "danger"],
  ];
  const frag = document.createDocumentFragment();
  for (const [label, answer, cls] of actions) {
    const b = el("button", "mx-button" + (cls ? " " + cls : ""), label);
    b.type = "button";
    b.addEventListener("click", () => answerPermission(ev.id, answer));
    frag.append(b);
  }
  dom.sheetActions.replaceChildren(frag);
  startTimer(ev.timeout);
}

async function answerPermission(id, answer) {
  try {
    await api.permission(id, answer);
  } catch (e) {
    toast("提交失败：" + e.message);
  } finally {
    closeSheet();
  }
}

function openQuestion(ev) {
  if (state.pending && state.pending.timer) clearTimeout(state.pending.timer);
  state.pending = { kind: "ask", id: ev.id };
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = ev.question || "问题";
  dom.sheetTool.textContent = "";
  dom.sheetBody.textContent = "";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;

  const frag = document.createDocumentFragment();
  const options = ev.options || [];
  if (options.length) {
    for (const opt of options) {
      const b = el("button", "mx-button ghost", opt);
      b.type = "button";
      b.addEventListener("click", () => answerQuestion(ev.id, opt));
      frag.append(b);
    }
  } else {
    const input = el("input", "mx-field");
    input.type = "text";
    input.placeholder = "回答…";
    input.id = "ask-input";
    dom.sheetBody.append(input);
    const b = el("button", "mx-button", "提交");
    b.type = "button";
    b.addEventListener("click", () => answerQuestion(ev.id, input.value));
    frag.append(b);
    setTimeout(() => input.focus(), 30);
  }
  const dismiss = el("button", "mx-button ghost", "忽略");
  dismiss.type = "button";
  dismiss.addEventListener("click", () => answerQuestion(ev.id, "", true));
  frag.append(dismiss);
  dom.sheetActions.replaceChildren(frag);
}

async function answerQuestion(id, text, dismiss) {
  try {
    await api.askUser(id, text, dismiss);
  } catch (e) {
    toast("提交失败：" + e.message);
  } finally {
    closeSheet();
  }
}

/* ── provider & key sheet ─────────────────────────────────────────── */

/* window.prompt()/confirm() would be a stock platform dialog: unstylable in a
 * browser and a different look again in the Android WebView. These two build
 * the same sheet the rest of the page uses, so asking for a name looks like
 * asking for a permission. */
function promptSheet(title, { value = "", placeholder = "", ok = "确定", note = "" } = {}) {
  return new Promise((resolve) => {
    closeSheet();
    dom.layer.hidden = false;
    dom.sheetTitle.textContent = title;
    dom.sheetTool.textContent = "";
    dom.sheetPreview.hidden = true;
    dom.sheetTimer.hidden = true;
    dom.sheetBody.style.whiteSpace = "normal";
    const input = el("input", "mx-field");
    input.type = "text";
    input.value = value;
    input.placeholder = placeholder;
    input.autocomplete = "off";
    input.spellcheck = false;
    const body = dom.sheetBody;
    body.replaceChildren();
    if (note) body.append(el("div", "faint", note));
    body.append(input);
    const take = () => {
      const v = input.value.trim();
      closeSheet();
      resolve(v);
    };
    input.addEventListener("keydown", (e) => {
      if (e.key === "Enter") {
        /* Committing an IME candidate is also Enter: without this a Chinese
         * name typed into the sheet closed it half-composed. */
        if (e.isComposing || e.keyCode === 229) return;
        e.preventDefault();
        take();
      }
    });
    const save = el("button", "mx-button", ok);
    save.type = "button";
    save.addEventListener("click", take);
    const cancel = el("button", "mx-button ghost", "取消");
    cancel.type = "button";
    cancel.addEventListener("click", () => {
      closeSheet();
      resolve(null);
    });
    dom.sheetActions.replaceChildren(save, cancel);
    state.pending = null;
    setTimeout(() => {
      input.focus();
      input.select();
    }, 30);
  });
}

function confirmSheet(title, note, ok = "确定") {
  return new Promise((resolve) => {
    closeSheet();
    dom.layer.hidden = false;
    dom.sheetTitle.textContent = title;
    dom.sheetTool.textContent = "";
    dom.sheetPreview.hidden = true;
    dom.sheetTimer.hidden = true;
    dom.sheetBody.style.whiteSpace = "normal";
    dom.sheetBody.replaceChildren(el("div", "faint", note || ""));
    const yes = el("button", "mx-button danger", ok);
    yes.type = "button";
    yes.addEventListener("click", () => {
      closeSheet();
      resolve(true);
    });
    const no = el("button", "mx-button ghost", "取消");
    no.type = "button";
    no.addEventListener("click", () => {
      closeSheet();
      resolve(false);
    });
    dom.sheetActions.replaceChildren(yes, no);
    state.pending = null;
    setTimeout(() => yes.focus(), 30);
  });
}

/* Web mode boots without a key on purpose (see main.c): on Android there is
 * no console to type one into, so the page is the only way in. This sheet
 * is also the provider/model picker — the same three POSTs the TUI's
 * /provider, /key and /model run. */
let setupBusy = false;

function closeSetup() {
  dom.layer.hidden = true;
  dom.sheetActions.replaceChildren();
  dom.sheetBody.replaceChildren();
  dom.sheetBody.style.whiteSpace = "";
}

async function openSetup(reason) {
  if (setupBusy) return;
  setupBusy = true;
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = "提供商与 API key";
  dom.sheetTool.textContent = reason || "";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;
  dom.sheetActions.replaceChildren();
  const body = dom.sheetBody;
  body.style.whiteSpace = "normal";
  body.replaceChildren(el("div", "faint", "读取提供商…"));

  let providers = [];
  let cur = null;
  try {
    const r = await api.providers();
    providers = (r && r.providers) || [];
    cur = (r && r.current) || null;
  } catch (e) {
    body.replaceChildren(el("div", "faint", "读取失败：" + e.message));
    setupBusy = false;
    return;
  }

  const selected = providers.find((p) => p.current) || providers[0] || null;

  const pick = el("select", "mx-field");
  pick.id = "setup-provider";
  for (const p of providers) {
    const o = el("option", null, p.name + (p.has_key ? "" : "（无 key）"));
    o.value = p.name;
    if (selected && p.name === selected.name) o.selected = true;
    pick.append(o);
  }

  const model = el("input", "mx-field");
  model.type = "text";
  model.id = "setup-model";
  model.placeholder = "模型";
  model.value = (selected && selected.model) || "";
  model.autocomplete = "off";
  model.spellcheck = false;

  const key = el("input", "mx-field");
  key.type = "password";
  key.id = "setup-key";
  key.placeholder = "API key（已保存的留空即可）";
  key.autocomplete = "off";
  key.spellcheck = false;

  const hint = el("div", "faint", "");
  const show = (p) => {
    if (!p) return;
    const env = p.key_env ? "，或设环境变量 " + p.key_env : "";
    hint.textContent = p.has_key
      ? `已配置（来源：${p.key_from || "saved"}${env}）`
      : `还没有 key${env}`;
    model.value = p.model || "";
    key.placeholder = p.has_key
      ? "换了才填（留空保持不变）"
      : "粘贴 API key";
  };
  show(selected);

  pick.addEventListener("change", () => show(providers.find((p) => p.name === pick.value)));

  const field = (label, node) => {
    const wrap = el("label", "setup-field");
    wrap.append(el("span", "setup-label", label), node);
    return wrap;
  };
  body.replaceChildren(
    field("提供商", pick),
    field("模型", model),
    field("API key", key),
    hint,
  );

  const save = el("button", "mx-button", "保存");
  save.type = "button";
  save.addEventListener("click", async () => {
    const name = pick.value;
    const secret = key.value.trim();
    const want = model.value.trim();
    save.disabled = true;
    try {
      if (secret) {
        /* /api/provider verifies the key against /v1/models and saves it
         * (0600); a rejection is a 401 with the provider's reason. */
        await api.setProvider(name, secret);
      } else if (name !== cur) {
        await api.setProvider(name);
      }
      if (want) await api.config({ model: want });
      toast("已保存");
      closeSetup();
      applyState(await api.state());
      await loadSessions();
    } catch (e) {
      toast(e.needKey ? "还需要一个 API key" : "保存失败：" + e.message);
      save.disabled = false;
    }
  });
  const cancel = el("button", "mx-button ghost", "关闭");
  cancel.type = "button";
  cancel.addEventListener("click", closeSetup);
  dom.sheetActions.append(save, cancel);
  setupBusy = false;
  setTimeout(() => (selected && selected.has_key ? model : key).focus(), 30);
}

/* ── settings sheet ───────────────────────────────────────────────── */

/* Everything /api/settings can change, in one place: the protocol the model
 * is asked to speak, the step ceiling, the tool profile, the work mode, each
 * tool's on/off, what needs confirmation, and the sandbox the shell runs in.
 * The TUI exposes the same set through /settings, /protocol, /tools,
 * /max-steps and /permissions; this is that screen. */
async function openSettings() {
  let s;
  try {
    s = await api.settings();
  } catch (e) {
    toast("读取设置失败：" + e.message);
    return;
  }
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = "运行设置";
  dom.sheetTool.textContent = s.sandbox ? "沙箱：" + s.sandbox.kind + (s.sandbox.active ? "" : "（未启用）") : "";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;
  dom.sheetBody.style.whiteSpace = "normal";

  const body = dom.sheetBody;
  body.replaceChildren();

  /* A change is applied on selection and reported in the status line; the
   * sheet stays open so several can be made in a row, like the TUI's. */
  const apply = async (patch, label) => {
    try {
      await api.setSettings(patch);
      toast(label);
      /* the tool list depends on the profile, so re-read */
      if (patch.tool_profile) openSettings();
    } catch (e) {
      toast("设置失败：" + e.message);
    }
  };

  const pick = (label, key, values, cur, note) => {
    const sel = el("select", "mx-field");
    for (const v of values) {
      const o = el("option", null, v);
      o.value = v;
      if (v === cur) o.selected = true;
      sel.append(o);
    }
    sel.addEventListener("change", () => apply({ [key]: sel.value }, label + "：" + sel.value));
    const wrap = el("label", "setup-field");
    wrap.append(el("span", "setup-label", label + (note ? "（" + note + "）" : "")), sel);
    body.append(wrap);
    return sel;
  };

  pick("工具协议", "protocol", s.protocols || [], s.protocol,
       "模型用什么方式报告工具调用，换模型后可能需要改");
  pick("工作模式", "mode", s.modes || MODE_ORDER, s.mode, "中途乱切建议 /new");
  pick("工具集", "tool_profile", s.profiles || ["default", "minimal"], s.tool_profile,
       "minimal 只留读写文件的工具");

  const steps = el("input", "mx-field");
  steps.type = "number";
  steps.min = "1";
  steps.max = "1000";
  steps.value = String(s.max_steps || 100);
  steps.addEventListener("change", () => apply({ max_steps: Number(steps.value) }, "步数上限：" + steps.value));
  const stepWrap = el("label", "setup-field");
  stepWrap.append(el("span", "setup-label", "单轮最多几步"), steps);
  body.append(stepWrap);

  /* confirmations: what makes a turn stop and ask */
  if (s.confirm) {
    const row = el("div", "check-row");
    for (const k of ["shell", "write", "net"]) {
      const lab = el("label", "check");
      const cb = el("input");
      cb.type = "checkbox";
      cb.checked = !!s.confirm[k];
      cb.addEventListener("change", () =>
        apply({ confirm: { [k]: cb.checked } }, "确认" + { shell: "命令", write: "写入", net: "联网" }[k] + "：" + (cb.checked ? "开" : "关")));
      lab.append(cb, el("span", null, { shell: "运行命令前确认", write: "写文件前确认", net: "联网前确认" }[k]));
      row.append(lab);
    }
    const wrap = el("div", "setup-field");
    wrap.append(el("span", "setup-label", "确认项（审批模式为 auto 时生效）"), row);
    body.append(wrap);
  }

  /* the tool list: a checkbox each, grouped by owner so the app:android tools
   * and the MCP ones read as extensions rather than as built-ins */
  const tools = s.tools || [];
  if (tools.length) {
    const head = el("div", "setup-label", `工具（${tools.filter((t) => t.on && t.available).length}/${tools.length} 可用）`);
    body.append(head);
    const list = el("div", "tool-list");
    for (const t of tools) {
      const lab = el("label", "check tool-row");
      const cb = el("input");
      cb.type = "checkbox";
      cb.checked = !!t.on && t.available !== false;
      cb.disabled = t.available === false;
      if (t.perm) lab.dataset.perm = t.perm;
      cb.addEventListener("change", () => apply({ tools: { [t.name]: cb.checked } }, t.name + (cb.checked ? "：开" : "：关")));
      lab.append(cb);
      lab.append(el("span", "tool-name", t.name));
      if (t.owner) lab.append(el("span", "tool-owner", t.owner));
      if (t.perm) lab.append(el("span", "tool-perm", t.perm));
      if (t.available === false) lab.append(el("span", "faint", t.why || "当前平台不可用"));
      else if (t.desc) lab.append(el("span", "tool-desc", t.desc));
      list.append(lab);
    }
    body.append(list);
  }

  if (s.sandbox) {
    const info = el("div", "faint");
    info.textContent = "沙箱：" + s.sandbox.kind + (s.sandbox.active ? "（已启用）" : "（未启用）");
    if (s.sandbox.labels) info.textContent += " · " + s.sandbox.labels;
    body.append(info);
  }

  const perms = el("button", "mx-button ghost", "权限规则…");
  perms.type = "button";
  perms.addEventListener("click", openPermissions);
  const about = el("button", "mx-button ghost", "关于与更新…");
  about.type = "button";
  about.addEventListener("click", openUpdate);
  const close = el("button", "mx-button", "关闭");
  close.type = "button";
  close.addEventListener("click", closeSheet);
  dom.sheetActions.replaceChildren(perms, about, close);
  state.pending = null;
}

/* ── about & update sheet ─────────────────────────────────────────── */

/** Copy text, with a path that works where the async clipboard does not: a
 *  WebView on http:// is not a secure context, so `navigator.clipboard` can
 *  be missing entirely there. */
async function copyText(text, done) {
  try {
    await navigator.clipboard.writeText(text);
    toast(done);
    return;
  } catch {
    /* fall through to the selection-based copy */
  }
  const ta = el("textarea");
  ta.value = text;
  ta.style.position = "fixed";
  ta.style.top = "-1000px";
  document.body.append(ta);
  ta.select();
  let ok = false;
  try {
    ok = document.execCommand("copy");
  } catch {
    ok = false;
  }
  ta.remove();
  toast(ok ? done : "复制失败，请长按选择链接");
}

/** Hand a URL to the platform. In the app a same-frame navigation is
 *  intercepted by MainActivity and turned into an ACTION_VIEW intent — the
 *  only way out of a WebView — so the page never lands on the URL itself. */
function openExternal(url) {
  if (!url) return;
  if (isNative) {
    window.location.href = url;
    return;
  }
  const w = window.open(url, "_blank", "noopener,noreferrer");
  if (!w) toast("浏览器拦下了新窗口，可复制链接手动打开");
}

/** Fill the sheet with the answer of one check. Split out because the sheet
 *  paints twice: once with the running version while the request is out,
 *  once with the verdict. */
function paintUpdate(u, checking) {
  const body = dom.sheetBody;
  body.replaceChildren();
  const s = state.snapshot || {};
  const cur = (u && u.current) || s.version || "";
  const plat = (u && u.platform) || s.platform || "";

  body.append(el("div", "setup-label", "当前版本"));
  body.append(el("div", null, "Hermit " + (cur || "—") + (plat ? " · " + plat : "")));

  if (checking) {
    body.append(el("div", "faint", "正在检查更新…"));
    return;
  }
  if (!u) return;
  if (u.error) {
    /* A failed check says nothing about whether an update exists, so it is
     * not reported as "已是最新". */
    body.append(el("div", "setup-label", "检查失败"));
    body.append(el("div", "faint", u.error));
    return;
  }
  body.append(el("div", "setup-label", u.newer ? "有新版" : "版本状态"));
  const line = el("div", null, u.newer ? `${u.latest} 已发布（当前 ${cur}）` : `已是最新（${u.latest || cur}）`);
  body.append(line);
  if (u.newer && u.page) {
    const row = el("div", "chip-row");
    const open = el("button", "mx-button", "打开发布页");
    open.type = "button";
    open.addEventListener("click", () => openExternal(u.page));
    const copy = el("button", "mx-button ghost", "复制链接");
    copy.type = "button";
    copy.addEventListener("click", () => copyText(u.page, "链接已复制"));
    row.append(open, copy);
    body.append(row);
    /* The engine does not install its own update: on a desktop hermit-update
     * or the package manager does, on a phone the APK installer does. Saying
     * that is better than a button that would write over a running binary. */
    body.append(el("div", "faint",
      "这里不自动安装：桌面用 hermit-update（或包管理器），手机装新的 APK。"));
  }
  const again = el("button", "mx-button ghost", "重新检查");
  again.type = "button";
  again.disabled = checking;
  again.addEventListener("click", () => runUpdateCheck(true));
  const close = el("button", "mx-button", "关闭");
  close.type = "button";
  close.addEventListener("click", closeSheet);
  dom.sheetActions.replaceChildren(again, close);
}

/** One check. `refresh` skips the engine's one-minute cache. */
async function runUpdateCheck(refresh) {
  dom.sheetActions.replaceChildren();
  paintUpdate(null, true);
  let u = null;
  try {
    u = await api.update(!!refresh);
  } catch (e) {
    u = { current: (state.snapshot && state.snapshot.version) || "", error: e.message };
  }
  paintUpdate(u, false);
  if (u && u.newer) toast(`${u.latest} 已发布`);
}

function openUpdate() {
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = "关于与更新";
  dom.sheetTool.textContent = "";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;
  dom.sheetBody.style.whiteSpace = "normal";
  state.pending = null;
  runUpdateCheck(false);
}

/* ── permissions sheet ────────────────────────────────────────────── */

/* The always-allow rules the engine has saved ("allow run_shell for
 * npm *)"). Read-only here plus a reset: editing the JSON by hand is what the
 * TUI documents, and a half-built rule editor would be worse than that. */
async function openPermissions() {
  let p;
  try {
    p = await api.permissions();
  } catch (e) {
    toast("读取权限失败：" + e.message);
    return;
  }
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = "权限规则";
  dom.sheetTool.textContent = p.file || "";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;
  dom.sheetBody.style.whiteSpace = "normal";

  const body = dom.sheetBody;
  body.replaceChildren();
  const rules = (p.rules || "").trim();
  if (rules) {
    const pre = el("pre", "sheet-preview");
    pre.hidden = false;
    pre.textContent = rules;
    body.append(pre);
  } else {
    body.append(el("div", "faint", "还没有保存任何规则。"));
  }
  for (const [key, label] of [["tools", "放行的工具"], ["shell_prefixes", "放行的命令前缀"]]) {
    const list = p[key] || [];
    if (!list.length) continue;
    body.append(el("div", "setup-label", label));
    const wrap = el("div", "chip-row");
    for (const v of list) wrap.append(el("span", "chip static", v));
    body.append(wrap);
  }

  const reset = el("button", "mx-button danger", "全部清除");
  reset.type = "button";
  reset.addEventListener("click", async () => {
    const ok = await confirmSheet("清除权限规则", "之后所有工具都会重新询问。", "清除");
    if (!ok) return;
    try {
      await api.resetPermissions();
      toast("已清除权限规则");
      closeSheet();
    } catch (e) {
      toast("清除失败：" + e.message);
    }
  });
  const back = el("button", "mx-button ghost", "返回设置");
  back.type = "button";
  back.addEventListener("click", openSettings);
  const close = el("button", "mx-button", "关闭");
  close.type = "button";
  close.addEventListener("click", closeSheet);
  dom.sheetActions.replaceChildren(reset, back, close);
  state.pending = null;
}

/* ── extensions sheet ─────────────────────────────────────────────── */

/* What the engine loaded from the workspace: MCP servers (and their state),
 * plugins, skills and the extension trust flag. Same data as TUI /extensions. */
async function openExtensions() {
  let x;
  try {
    x = await api.extensions();
  } catch (e) {
    toast("读取扩展失败：" + e.message);
    return;
  }
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = "扩展";
  dom.sheetTool.textContent = x.enabled ? "" : "工具集为 minimal：扩展未加载";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;
  dom.sheetBody.style.whiteSpace = "normal";

  const body = dom.sheetBody;
  body.replaceChildren();

  /* Trust decides whether the workspace's own .agent/plugins and
   * .agent/mcp.json load at all, so it is stated, not just a button label. */
  if (!x.trusted) {
    body.append(el("div", "faint",
      "未信任本工作区：.agent/plugins 与 .agent/mcp.json 不会加载，只加载全局扩展。"));
  }

  const section = (title, rows, render) => {
    if (!rows || !rows.length) return;
    body.append(el("h3", "sheet-sub", `${title}（${rows.length}）`));
    for (const r of rows) body.append(render(r));
  };

  section("MCP 服务器", x.mcp, (m) => {
    const row = el("div", "ext-row");
    row.append(el("span", "ext-name", m.name || "?"));
    row.append(el("span", "ext-state", m.state || "?"));
    const meta = [m.command, m.tools ? m.tools + " 个工具" : "", m.error || ""].filter(Boolean).join(" · ");
    if (meta) row.append(el("span", "faint", meta));
    return row;
  });
  section("插件", x.plugins, (p) => {
    const row = el("div", "ext-row");
    row.append(el("span", "ext-name", p.name || "?"));
    const meta = [p.version, p.tools ? p.tools + " 个工具" : "", p.error || ""].filter(Boolean).join(" · ");
    if (meta) row.append(el("span", "faint", meta));
    return row;
  });
  section("技能", x.skills, (s) => {
    const row = el("button", "ext-row clickable");
    row.type = "button";
    row.append(el("span", "ext-name", "/" + (s.name || "?")));
    if (s.desc) row.append(el("span", "faint", s.desc));
    row.addEventListener("click", () => {
      closeSheet();
      runSkill(s.name);
    });
    return row;
  });
  /* sub-agent roles (workspace .agent/roles/*.md) — a role is a prompt
   * template the task tool can spawn, so it is listed but not runnable from
   * here: the model picks one. */
  section("子代理角色", x.roles, (r) => {
    const row = el("div", "ext-row");
    row.append(el("span", "ext-name", r.name || "?"));
    if (r.read_only) row.append(el("span", "ext-state", "只读"));
    const meta = [r.model, r.desc].filter(Boolean).join(" · ");
    if (meta) row.append(el("span", "faint", meta));
    return row;
  });
  /* runs: the sub-agents this session has started, with their state. The
   * worker id cst_worker_cancel wants is the record's file ("sub-3"), and a
   * running one gets a stop button — docs/workers.md promises exactly this
   * entry in the WebUI. */
  section("本次运行的子代理", x.runs, (r) => {
    const row = el("div", "ext-row");
    row.append(el("span", "ext-name", (r.role || "?") + " " + (r.status || "")));
    const meta = [
      r.model,
      r.requests ? `${r.requests}/${r.max_steps || "?"} 请求` : "",
      r.steps ? r.steps + " 步" : "",
      r.tools ? r.tools + " 次工具" : "",
      r.prompt_tokens && r.cached_tokens !== null && r.cached_tokens !== undefined
        ? "缓存 " + Math.round((r.cached_tokens / r.prompt_tokens) * 100) + "%"
        : "",
      r.ms ? Math.round(r.ms / 100) / 10 + " s" : "",
    ].filter(Boolean).join(" · ");
    if (meta) row.append(el("span", "faint", meta));
    if (r.status === "running" && r.file) {
      const stop = el("button", "mx-button ghost run-stop", "停止");
      stop.type = "button";
      stop.addEventListener("click", async () => {
        try {
          await api.cancelWorker(r.file);
          toast("已请求停止 " + r.file);
          openExtensions();
        } catch (e) {
          toast(e.status === 404 ? "这个子代理已经结束" : "停止失败：" + e.message);
        }
      });
      row.append(stop);
    }
    return row;
  });

  /* the shared budget of this turn's delegations: what is left explains why
   * the next task() may be refused. */
  const b = x.worker_budget;
  if (b && (b.delegations || b.requests)) {
    body.append(el("h3", "sheet-sub", "本轮子代理预算"));
    body.append(el("div", "faint",
      `委派 ${b.delegations || 0}/${b.max_tasks || "?"} · 请求 ${b.requests || 0}/${b.max_requests || "?"}` +
      ` · 输入 ${fmtTokens(b.prompt_tokens || 0)} · 输出 ${fmtTokens(b.output_tokens || 0)}` +
      (b.cached_tokens !== null && b.cached_tokens !== undefined
        ? ` · 命中 ${fmtTokens(b.cached_tokens)}`
        : " · 命中未知") +
      (b.cost ? ` · ${(b.currency || "$") + Number(b.cost).toFixed(4)}` : "")));
  }

  /* .agent/workers.json: role → profile → provider/model routing and the
   * budgets. Shown as data, edited as JSON (the engine validates it and
   * answers with the reason), same file the TUI's /agents config writes. */
  appendWorkersSection(body);

  /* Nothing loaded is a normal state (a fresh workspace), but silence would
   * read as a broken page: say where extensions come from. */
  if (!(x.mcp || []).length && !(x.plugins || []).length && !(x.skills || []).length) {
    body.append(el("div", "faint",
      x.enabled
        ? "这个工作区没有扩展。放进 .agent/plugins/、.agent/mcp.json 或 .agent/skills/ 后重新加载。"
        : "工具集为 minimal，扩展没有加载。到 运行设置 里把工具集改成 default。"));
  }

  if (x.report) {
    const pre = el("pre", "sheet-preview");
    pre.hidden = false;
    pre.textContent = x.report;
    body.append(pre);
  }

  const reload = el("button", "mx-button ghost", "重新加载");
  reload.type = "button";
  reload.addEventListener("click", async () => {
    try {
      await api.reloadExtensions();
      toast("已重新加载扩展");
      openExtensions();
    } catch (e) {
      toast("重新加载失败：" + e.message);
    }
  });
  const trust = el("button", "mx-button ghost", x.trusted ? "撤销信任" : "信任本工作区");
  trust.type = "button";
  trust.addEventListener("click", async () => {
    try {
      await api.trustExtensions(!x.trusted);
      toast(x.trusted ? "已撤销信任" : "已信任本工作区");
      openExtensions();
    } catch (e) {
      toast("操作失败：" + e.message);
    }
  });
  const close = el("button", "mx-button", "关闭");
  close.type = "button";
  close.addEventListener("click", closeSheet);
  dom.sheetActions.replaceChildren(reload, trust, close);
  state.pending = null;
}

/* `.agent/workers.json` — which profile (provider/model) each role runs on,
 * and the delegation budgets. The TUI edits it with /agents config <JSON>;
 * the page does the same thing with a text area and the engine's own
 * validation, so a typo comes back as its reason instead of being stored. */
function appendWorkersSection(body) {
  const wrap = el("div");
  wrap.append(el("h3", "sheet-sub", "模型与 worker 配置"));
  const note = el("div", "faint", "读取 .agent/workers.json…");
  wrap.append(note);
  body.append(wrap);
  api
    .workers()
    .then((w) => {
      note.remove();
      const ta = el("textarea", "mx-field workers-json");
      ta.spellcheck = false;
      ta.value = JSON.stringify(w || {}, null, 2);
      ta.rows = 10;
      wrap.append(ta);
      wrap.append(el("div", "faint",
        "roles 里的角色绑定到 profiles 里的档案（provider + model）；留空 profile 就继承主 agent。" +
        "保存后立刻对下一次委派生效。"));
      const save = el("button", "mx-button ghost", "保存 worker 配置");
      save.type = "button";
      save.addEventListener("click", async () => {
        let parsed;
        try {
          parsed = JSON.parse(ta.value);
        } catch (e) {
          toast("不是合法 JSON：" + e.message);
          return;
        }
        try {
          await api.setWorkers(parsed);
          toast("worker 配置已保存");
        } catch (e) {
          toast("保存失败：" + e.message);
        }
      });
      wrap.append(save);
    })
    .catch((e) => {
      note.textContent = "读取配置失败：" + e.message;
    });
}

/* A skill runs as a turn: the engine inlines its instructions before the task
 * the user is about to type. The choice is held here (and shown as a chip in
 * the composer) until send() turns it into POST /api/skill. */
async function runSkill(name) {
  if (!name) return;
  state.pendingSkill = name;
  dom.skillChip.hidden = false;
  dom.skillName.textContent = name;
  dom.input.value = "";
  autosize();
  dom.input.placeholder = `用技能 ${name} 做什么？（回车开始）`;
  dom.input.focus();
}

function clearSkill() {
  state.pendingSkill = null;
  dom.skillChip.hidden = true;
  dom.skillName.textContent = "";
  dom.input.placeholder = "给 Hermit 发消息…";
}

/* `/skill 名字 [任务]` — the TUI's command. With a task it starts the turn
 * now; without one it arms the composer (same chip as clicking the skill in
 * /extensions). */
function runSkillCmd(arg) {
  const words = (arg || "").trim().split(/\s+/);
  const name = words.shift() || "";
  if (!name) {
    openExtensions();
    return;
  }
  const task = words.join(" ").trim();
  if (task) {
    if (state.busy) return toast("这一轮还在运行");
    api
      .runSkill(name, task)
      .then(() => toast("已用技能 " + name + " 开始一轮"))
      .catch((e) => toast(e.status === 404 ? "没有 " + name + " 这个技能" : "启动失败：" + e.message));
    return;
  }
  runSkill(name);
}

/* POST /api/init: a turn whose prompt is the engine's own "write an
 * AGENTS.md" instruction (cst_init_prompt), the same one the TUI's /init
 * queues. */
async function initWorkspace() {
  if (state.busy) return toast("这一轮还在运行");
  try {
    await api.init();
    dom.input.value = "";
    autosize();
  } catch (e) {
    toast(e.status === 409 ? "上一轮还在运行" : "启动失败：" + e.message);
  }
}

/* ── workspace sheet + left-rail recent list ──────────────────────── */

const WS_RECENT_KEY = "hermit-workspaces";
const WS_RECENT_MAX = 12;

function shortPath(path) {
  if (!path) return "";
  return path.replace(/^\/home\/[^/]+/, "~");
}

function workspaceLabel(path) {
  const p = shortPath(path).replace(/\/+$/, "");
  const i = p.lastIndexOf("/");
  return i >= 0 ? p.slice(i + 1) || p : p || "工作区";
}

function loadRecentWorkspaces() {
  try {
    const raw = JSON.parse(localStorage.getItem(WS_RECENT_KEY) || "[]");
    return Array.isArray(raw) ? raw.filter((x) => typeof x === "string" && x) : [];
  } catch {
    return [];
  }
}

function saveRecentWorkspaces(list) {
  setPref(WS_RECENT_KEY, JSON.stringify(list.slice(0, WS_RECENT_MAX)));
}

const WS_SESS_KEY = "hermit-ws-sessions";
const WS_OPEN_KEY = "hermit-ws-open";

/** Remember a workspace path (MRU). Browser-local — engine has no recent list. */
function rememberWorkspace(path) {
  if (!path) return;
  const next = [path].concat(loadRecentWorkspaces().filter((p) => p !== path));
  saveRecentWorkspaces(next);
}

function forgetWorkspace(path) {
  saveRecentWorkspaces(loadRecentWorkspaces().filter((p) => p !== path));
  const map = loadSessionCache();
  delete map[path];
  saveSessionCache(map);
  const open = loadOpenFolders();
  delete open[path];
  saveOpenFolders(open);
  paintWorkspaceTree();
}

function loadSessionCache() {
  try {
    const o = JSON.parse(localStorage.getItem(WS_SESS_KEY) || "{}");
    return o && typeof o === "object" ? o : {};
  } catch {
    return {};
  }
}

function saveSessionCache(map) {
  try {
    localStorage.setItem(WS_SESS_KEY, JSON.stringify(map));
  } catch {
    /* ignore */
  }
}

function cacheSessionsForWorkspace(path, sessions) {
  if (!path) return;
  const map = loadSessionCache();
  map[path] = (sessions || []).map((s) => ({
    id: s.id,
    title: s.title || "(未命名)",
    messages: Number(s.messages) || 0,
    mtime: Number(s.mtime) || 0,
  }));
  saveSessionCache(map);
}

function sessionsForWorkspace(path, currentWs) {
  if (path === currentWs) return state.sessions || [];
  return loadSessionCache()[path] || [];
}

function loadOpenFolders() {
  try {
    const o = JSON.parse(localStorage.getItem(WS_OPEN_KEY) || "{}");
    return o && typeof o === "object" ? o : {};
  } catch {
    return {};
  }
}

function saveOpenFolders(map) {
  try {
    localStorage.setItem(WS_OPEN_KEY, JSON.stringify(map));
  } catch {
    /* ignore */
  }
}

function isFolderOpen(path, currentWs) {
  const open = loadOpenFolders();
  if (Object.prototype.hasOwnProperty.call(open, path)) return !!open[path];
  return path === currentWs; /* current workspace expands by default */
}

function setFolderOpen(path, on) {
  const open = loadOpenFolders();
  open[path] = !!on;
  saveOpenFolders(open);
}

function folderIconSvg() {
  const ns = "http://www.w3.org/2000/svg";
  const svg = document.createElementNS(ns, "svg");
  svg.setAttribute("viewBox", "0 0 16 16");
  svg.setAttribute("width", "14");
  svg.setAttribute("height", "14");
  svg.setAttribute("aria-hidden", "true");
  svg.classList.add("ws-folder-icon");
  const p = document.createElementNS(ns, "path");
  p.setAttribute("d", "M2 4.5A1.5 1.5 0 0 1 3.5 3h3l1.2 1.4H12.5A1.5 1.5 0 0 1 14 5.9v5.6A1.5 1.5 0 0 1 12.5 13h-9A1.5 1.5 0 0 1 2 11.5z");
  p.setAttribute("fill", "none");
  p.setAttribute("stroke", "currentColor");
  p.setAttribute("stroke-width", "1.3");
  p.setAttribute("stroke-linejoin", "round");
  svg.append(p);
  return svg;
}

/**
 * DSH/Harness tree: each workspace is a folder; conversations nest under it.
 * Live sessions for the current workspace; cached titles for others.
 */
function paintWorkspaceTree() {
  if (!dom.wsTree) return;
  const curWs = (state.snapshot && state.snapshot.workspace) || "";
  const curSess = state.snapshot && state.snapshot.session;
  if (curWs) rememberWorkspace(curWs);
  const paths = loadRecentWorkspaces();
  const q = (state.filter || "").trim().toLowerCase();

  if (!paths.length) {
    dom.wsTree.replaceChildren(el("div", "faint", "还没有工作区 · 点 + 添加"));
    return;
  }

  const frag = document.createDocumentFragment();
  let any = false;
  for (const path of paths) {
    const isCur = path === curWs;
    const open = isFolderOpen(path, curWs);
    let sessions = sessionsForWorkspace(path, curWs);
    if (q) {
      sessions = sessions.filter((s) => (s.title || "").toLowerCase().includes(q));
      if (!sessions.length && !workspaceLabel(path).toLowerCase().includes(q)
          && !shortPath(path).toLowerCase().includes(q)) {
        continue;
      }
    }
    any = true;

    const folder = el("div", "ws-folder");
    folder.dataset.current = isCur ? "true" : "false";
    folder.dataset.open = open ? "true" : "false";

    const head = el("div", "ws-folder-head");
    const twist = el("button", "ws-twist", open ? "▾" : "▸");
    twist.type = "button";
    twist.title = open ? "收起" : "展开";
    twist.addEventListener("click", (e) => {
      e.stopPropagation();
      setFolderOpen(path, !open);
      paintWorkspaceTree();
    });
    const main = el("button", "ws-folder-main");
    main.type = "button";
    main.title = path + (isCur ? "（当前）" : " · 点按切换并展开");
    main.append(folderIconSvg());
    const label = el("span", "ws-folder-label");
    label.append(el("span", "ws-folder-name", workspaceLabel(path)));
    label.append(el("span", "ws-folder-path", shortPath(path)));
    main.append(label);
    main.addEventListener("click", async () => {
      if (!isCur) {
        setFolderOpen(path, true);
        await switchWorkspace(path);
        return;
      }
      setFolderOpen(path, !open);
      paintWorkspaceTree();
    });
    head.append(twist, main);
    if (!isCur) {
      const x = el("button", "ws-row-x", "×");
      x.type = "button";
      x.title = "从列表移除";
      x.addEventListener("click", (e) => {
        e.stopPropagation();
        forgetWorkspace(path);
      });
      head.append(x);
    }
    folder.append(head);

    if (open) {
      const kids = el("div", "ws-folder-kids");
      if (!sessions.length) {
        kids.append(el("div", "ws-empty faint",
          isCur ? (q ? "没有匹配的会话" : "还没有会话") : "切换到此工作区后加载会话"));
      } else {
        for (const s of sessions) {
          const item = el("div", "tree-session");
          const row = el("button", "tree-session-row");
          row.type = "button";
          row.dataset.id = s.id;
          const active = isCur && s.id === curSess;
          row.setAttribute("aria-current", active ? "true" : "false");
          row.append(el("span", "tree-session-bar"));
          row.append(el("span", "tree-session-title", s.title || "(未命名)"));
          row.append(el("span", "tree-session-age", s.mtime ? timeAgoShort(s.mtime) : ""));
          row.append(el("span", "tree-session-enter", "进入"));
          row.title = "点按进入此会话";
          row.addEventListener("click", () => openSessionInWorkspace(path, s.id));
          if (isCur) {
            row.addEventListener("dblclick", () => renameSession(s));
            const more = el("button", "session-more", "⋯");
            more.type = "button";
            more.title = "会话操作";
            more.addEventListener("click", (e) => {
              e.stopPropagation();
              const items = [["重命名", () => renameSession(s)]];
              if (s.id === curSess) items.push(["导出 Markdown", () => exportMd()]);
              items.push(["删除", () => deleteSession(s), "danger"]);
              openRowMenu(more, items);
            });
            item.append(row, more);
          } else {
            item.append(row);
          }
          kids.append(item);
        }
      }
      folder.append(kids);
    }
    frag.append(folder);
  }
  if (!any) {
    dom.wsTree.replaceChildren(el("div", "faint", q ? "没有匹配的工作区或会话" : "还没有工作区"));
    return;
  }
  dom.wsTree.replaceChildren(frag);
}

async function openSessionInWorkspace(wsPath, sessionId) {
  const curWs = state.snapshot && state.snapshot.workspace;
  try {
    if (wsPath !== curWs) {
      setFolderOpen(wsPath, true);
      await api.workspace(wsPath);
      rememberWorkspace(wsPath);
      applyState(await api.state());
      await loadSessions();
      await resync();
      refreshFileList();
    }
    if (sessionId && !(state.snapshot && state.snapshot.session === sessionId)) {
      await api.switchSession(sessionId);
      await loadSessions();
      await resync();
    }
    closeDrawers();
    /* Mobile: after entering a session, land in the transcript + composer. */
    enterSessionFocus(sessionId);
  } catch (e) {
    toast("打开会话失败：" + e.message);
  }
}

function enterSessionFocus(sessionId) {
  const row = state.sessions.find((s) => s.id === sessionId);
  const title = (row && row.title) || "会话";
  if (dom.topbarTitle) dom.topbarTitle.textContent = title;
  const thread = dom.thread;
  if (thread) {
    state.stickBottom = true;
    thread.scrollTop = thread.scrollHeight;
  }
  /* Soft focus composer so IME can open on the next tap without fighting
   * the drawer close animation on coarse pointers. */
  setTimeout(() => {
    if (dom.input && !dom.ptyLayer?.hidden) return;
    if (dom.input) dom.input.focus({ preventScroll: true });
  }, 80);
}

async function switchWorkspace(path) {
  const want = (path || "").trim();
  if (!want) return;
  try {
    await api.workspace(want);
    toast("已切换到 " + shortPath(want));
    rememberWorkspace(want);
    setFolderOpen(want, true);
    applyState(await api.state());
    await loadSessions();
    await resync();
    refreshFileList();
  } catch (e) {
    toast("切换失败：" + e.message);
  }
}

/* Switching the workspace re-binds MCP servers, plugins and the task tool and
 * starts a new session there (h_workspace does all three). */
async function openWorkspace() {
  const cur = (state.snapshot && state.snapshot.workspace) || "";
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = "工作区";
  dom.sheetTool.textContent = "";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;
  dom.sheetBody.style.whiteSpace = "normal";
  const body = dom.sheetBody;
  body.replaceChildren();

  const field = el("label", "setup-field");
  const input = el("input", "mx-field");
  input.type = "text";
  input.value = cur;
  input.spellcheck = false;
  input.autocomplete = "off";
  field.append(el("span", "setup-label", "工作区根目录（绝对路径）"), input);
  body.append(field);
  body.append(el("div", "faint", "切换会重新加载该目录的扩展，并开始一个新会话。工作区与其下会话树保存在本机浏览器。"));

  const recent = loadRecentWorkspaces().filter((p) => p !== cur);
  if (recent.length) {
    body.append(el("div", "setup-label", "最近"));
    for (const path of recent.slice(0, 6)) {
      const row = el("button", "diff-file");
      row.type = "button";
      row.append(el("span", "diff-name", shortPath(path)));
      row.addEventListener("click", () => {
        input.value = path;
      });
      body.append(row);
    }
  }

  const go = el("button", "mx-button", "切换");
  go.type = "button";
  go.addEventListener("click", async () => {
    const path = input.value.trim();
    if (!path) return;
    go.disabled = true;
    closeSheet();
    await switchWorkspace(path);
  });
  const close = el("button", "mx-button ghost", "关闭");
  close.type = "button";
  close.addEventListener("click", closeSheet);
  dom.sheetActions.replaceChildren(go, close);
  state.pending = null;
  setTimeout(() => input.focus(), 0);
}

/* ── task sheet (runtime controls and jobs) ───────────────────────── */

/* Write a worktree report into the job card it belongs to, reusing the card's
 * output box (or adding one when the job printed nothing). */
function jobOutput(card, text) {
  let pre = card.querySelector("pre.job-out");
  if (!pre) {
    pre = el("pre", "job-out");
    card.append(pre);
  }
  pre.textContent = text;
}

/* Interactive PTY overlay. Jobs panel stays for agent background work;
 * this is a real shell on a Hermit-owned PTY master. */
async function openTerm() {
  closeMoreMenu();
  closeDrawers();
  if (!dom.ptyLayer || !dom.ptyBody) {
    toast("此构建没有终端面板");
    return;
  }
  dom.ptyLayer.hidden = false;
  if (!state.pty.term) {
    state.pty.term = createTerm(dom.ptyBody);
    state.pty.term.el.addEventListener("keydown", onPtyKey);
    state.pty.term.el.addEventListener("paste", onPtyPaste);
  }
  const size = state.pty.term.measure();
  state.pty.term.resize(size.cols, size.rows);
  if (!state.pty.id && !state.pty.opening) {
    await startPty(size.cols, size.rows);
  } else if (state.pty.id) {
    try {
      await api.ptyResize(state.pty.id, size.cols, size.rows);
    } catch (_) { /* ignore */ }
  }
  state.pty.term.focus();
}

async function startPty(cols, rows) {
  state.pty.opening = true;
  if (dom.ptyShell) dom.ptyShell.textContent = "启动中…";
  try {
    const r = await api.ptyOpen(cols, rows);
    state.pty.id = r.id;
    state.pty.shell = r.shell || "";
    if (dom.ptyShell)
      dom.ptyShell.textContent = shortPath(state.pty.shell) || state.pty.shell;
  } catch (e) {
    toast("无法打开终端：" + e.message);
    if (dom.ptyShell) dom.ptyShell.textContent = "启动失败";
  } finally {
    state.pty.opening = false;
  }
}

async function closeTerm(kill) {
  if (!dom.ptyLayer) return;
  dom.ptyLayer.hidden = true;
  if (kill && state.pty.id) {
    const id = state.pty.id;
    state.pty.id = null;
    try { await api.ptyClose(id); } catch (_) { /* already gone */ }
  }
}

async function restartPty() {
  if (state.pty.id) {
    const id = state.pty.id;
    state.pty.id = null;
    try { await api.ptyClose(id); } catch (_) { /* ignore */ }
  }
  if (state.pty.term) {
    state.pty.term.destroy();
    state.pty.term = createTerm(dom.ptyBody);
    state.pty.term.el.addEventListener("keydown", onPtyKey);
    state.pty.term.el.addEventListener("paste", onPtyPaste);
  }
  const size = state.pty.term ? state.pty.term.measure() : { cols: 80, rows: 24 };
  if (state.pty.term) state.pty.term.resize(size.cols, size.rows);
  await startPty(size.cols, size.rows);
  if (state.pty.term) state.pty.term.focus();
}

function onPtyKey(e) {
  if (!state.pty.id) return;
  if (e.key === "Escape") {
    e.preventDefault();
    closeTerm(false);
    return;
  }
  let data = "";
  if (e.key === "Enter") data = "\r";
  else if (e.key === "Backspace") data = "\u007f";
  else if (e.key === "Tab") data = "\t";
  else if (e.key === "ArrowUp") data = "\u001b[A";
  else if (e.key === "ArrowDown") data = "\u001b[B";
  else if (e.key === "ArrowRight") data = "\u001b[C";
  else if (e.key === "ArrowLeft") data = "\u001b[D";
  else if (e.key === "Home") data = "\u001b[H";
  else if (e.key === "End") data = "\u001b[F";
  else if (e.key.length === 1 && !e.ctrlKey && !e.altKey && !e.metaKey) data = e.key;
  else if (e.ctrlKey && e.key.length === 1) {
    const code = e.key.toUpperCase().charCodeAt(0) - 64;
    if (code >= 1 && code <= 26) data = String.fromCharCode(code);
  }
  if (!data) return;
  e.preventDefault();
  api.ptyInput(state.pty.id, data).catch(() => {});
}

function onPtyPaste(e) {
  if (!state.pty.id) return;
  const text = e.clipboardData && e.clipboardData.getData("text");
  if (!text) return;
  e.preventDefault();
  api.ptyInput(state.pty.id, text).catch(() => {});
}

/* TUI /task as a panel: what the agent is doing (goal, status, evidence),
 * the background jobs with their output, and the three switches the runtime
 * honours mid-turn — read-only, pause, delegation. Those three are what an
 * "it is about to do something I did not ask for" moment needs. */
async function openTask() {
  let t;
  try {
    t = await api.task();
  } catch (e) {
    toast("读取任务失败：" + e.message);
    return;
  }
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = "任务";
  dom.sheetTool.textContent = t.goal || "";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;
  dom.sheetBody.style.whiteSpace = "normal";
  const body = dom.sheetBody;
  body.replaceChildren();

  body.append(el("div", "faint",
    `状态：${t.status || "—"} · 证据 ${t.evidence_count || 0} 条 · 失败工具 ${t.failed_tools || 0}`));

  /* the three switches: each takes effect immediately and cancels stale
   * actions (cst_runtime_controls), so the label says what will happen */
  const row = el("div", "check-row");
  const sw = (key, label, on) => {
    const lab = el("label", "check");
    const cb = el("input");
    cb.type = "checkbox";
    cb.checked = !!on;
    cb.addEventListener("change", async () => {
      try {
        await api.taskControl({ [key]: cb.checked });
        toast(label + (cb.checked ? "：开" : "：关"));
      } catch (e) {
        toast("设置失败：" + e.message);
        cb.checked = !cb.checked;
      }
    });
    lab.append(cb, el("span", null, label));
    row.append(lab);
  };
  sw("read_only", "只读（不写文件、不跑命令）", t.read_only);
  sw("paused", "暂停（排队中的动作不再开始）", t.paused);
  sw("delegation", "允许委派给子代理", t.delegation);
  const swWrap = el("div", "setup-field");
  swWrap.append(el("span", "setup-label", "运行控制"), row);
  body.append(swWrap);

  const jobs = t.jobs || [];
  if (!jobs.length) {
    body.append(el("div", "faint", "没有后台任务。run_shell 之类的长命令会在这里列出来。"));
  } else {
    body.append(el("h3", "sheet-sub", `后台任务（${jobs.length}）`));
    for (const j of jobs) {
      const card = el("div", "job-card");
      const head = el("div", "job-head");
      head.append(el("span", "job-kind", j.kind || "job"));
      head.append(el("span", "job-status", j.status || "?"));
      head.append(el("span", "faint", j.job_id || ""));
      if (j.status === "running" || j.status === "queued") {
        const stop = el("button", "mx-button ghost job-stop", "停止");
        stop.type = "button";
        stop.addEventListener("click", async () => {
          try {
            await api.cancelJob(j.job_id, false);
            toast("已请求停止 " + j.job_id);
            openTask();
          } catch (e) {
            toast("停止失败：" + e.message);
          }
        });
        head.append(stop);
      }
      card.append(head);
      if (j.summary) card.append(el("div", "faint", j.summary));
      if (j.output) {
        const pre = el("pre", "job-out");
        pre.textContent = j.output;
        card.append(pre);
      }
      /* An edit worker runs in an isolated Git worktree; its delta is reviewed
       * and merged here rather than by hand, which is what /api/worktree is.
       * The path is in the job's own output line ("[isolated worktree=…]"). */
      const wt = /\[isolated worktree=([^;\]]+)/.exec(j.output || j.summary || "");
      if (wt) {
        const bar = el("div", "job-actions");
        for (const [label, integrate] of [["预览改动", false], ["集成到工作区", true]]) {
          const b = el("button", "mx-button ghost", label);
          b.type = "button";
          b.addEventListener("click", async () => {
            b.disabled = true;
            try {
              const r = await api.worktree(wt[1], integrate);
              jobOutput(card, (r && r.output) || label + "：完成");
              if (integrate) toast("已合并到工作区（未动你的 git index）");
            } catch (e) {
              const body = (e && e.body) || {};
              jobOutput(card, body.output || ("失败：" + e.message));
            } finally {
              b.disabled = false;
            }
          });
          bar.append(b);
        }
        card.append(bar);
      }
      body.append(card);
    }
  }

  const again = el("button", "mx-button ghost", "刷新");
  again.type = "button";
  again.addEventListener("click", openTask);
  const close = el("button", "mx-button", "关闭");
  close.type = "button";
  close.addEventListener("click", closeSheet);
  dom.sheetActions.replaceChildren(again, close);
  state.pending = null;
}

/* ── toast ────────────────────────────────────────────────────────── */

let toastTimer = null;
function toast(msg) {
  dom.hintStatus.textContent = msg;
  if (toastTimer) clearTimeout(toastTimer);
  toastTimer = setTimeout(() => {
    if (state.busy) return;
    dom.hintStatus.textContent =
      (state.snapshot && state.snapshot.plan_mode) ? "计划模式" : "就绪";
  }, 4000);
}

/* ── commands ─────────────────────────────────────────────────────── */

const CMDS = commands();

/* What a command may do. The table in commands.js is data; this object is the
 * only thing it can reach, so a new command cannot quietly grow a dependency
 * on the DOM. */
const cmdCtx = {
  toast,
  newSession,
  openDrawer,
  cancel,
  toggleTheme,
  openSetup,
  openPalette,
  renameCurrent: () => {
    const id = state.snapshot && state.snapshot.session;
    const row = state.sessions.find((s) => s.id === id);
    if (row) renameSession(row);
  },
  retry: () => runAction("retry"),
  editLast,
  copyLast,
  exportMd,
  undo,
  compact,
  showDiff,
  pickModel,
  setEffort,
  setApproval,
  setConfig,
  setMode,
  setToggle,
  setDetails,
  openSettings,
  openPermissions,
  openExtensions,
  openWorkspace,
  initWorkspace,
  runSkillCmd,
  openTask,
  openTerm,
  openForge,
  openUpdate,
};

/* The approval chip and Shift+Tab cycle the same three values; both call this
 * so the label, the config POST and the toast cannot disagree. */
const APPROVAL_ORDER = ["ask", "auto", "yolo"];

/** What the chip means in one line, for its tooltip. The chip is the only
 *  place the mode is named now, so hovering it has to explain itself. */
function approvalTitle(mode) {
  const help = {
    ask: "ask：每个 shell、写盘、联网操作都先问我",
    auto: "auto：沙箱内的操作直接跑，越界才问",
    yolo: "yolo：全部不问（本轮生效，重启恢复 auto）",
  };
  return (help[mode] || "") + " · Shift+Tab 或点按切换";
}

async function setApproval(mode) {
  const order = APPROVAL_ORDER;
  const want = mode || order[(order.indexOf((state.snapshot && state.snapshot.approval) || "auto") + 1) % order.length];
  if (!order.includes(want)) return toast("审批模式只能是 " + order.join(" / "));
  try {
    await api.config({ approval: want });
    toast("审批模式：" + want);
  } catch (e) {
    toast("切换失败：" + e.message);
  }
}

async function setConfig(patch, label) {
  try {
    /* Optimistic merge first so Plan/Build (and other gauges) flip immediately
     * and never flash through a wiped snapshot. /api/config itself only ACKs. */
    if (state.snapshot) {
      Object.assign(state.snapshot, patch);
      applyState(state.snapshot);
    }
    await api.config(patch);
    applyState(await api.state());
    toast(label);
  } catch (e) {
    try {
      applyState(await api.state());
    } catch {
      /* stream / next paint will catch up */
    }
    toast("设置失败：" + e.message);
  }
}

/** Plan ↔ Build with an in-flight lock (double-click used to race on stale snapshot). */
async function setPlanMode(wantPlan) {
  if (state.planToggleBusy) return;
  const cur = !!(state.snapshot && state.snapshot.plan_mode);
  if (!!wantPlan === cur) return;
  state.planToggleBusy = true;
  try {
    await setConfig({ plan_mode: !!wantPlan }, wantPlan ? "计划模式" : "构建模式");
  } finally {
    state.planToggleBusy = false;
  }
}

async function togglePlanMode() {
  await setPlanMode(!(state.snapshot && state.snapshot.plan_mode));
}

const MODE_ORDER = ["coding", "general", "math"];

async function setMode(arg) {
  const want = (arg || "").trim().toLowerCase();
  if (!want) {
    pickMode();
    return;
  }
  if (!MODE_ORDER.includes(want)) {
    toast("工作模式只能是 " + MODE_ORDER.join(" / "));
    return;
  }
  const cur = (state.snapshot && state.snapshot.mode) || "coding";
  if (want === cur) {
    toast("已是 " + want);
    return;
  }
  try {
    await api.setSettings({ mode: want });
    /* SSE state follows; refresh immediately so the gauge flips now. */
    try {
      applyState(await api.state());
    } catch {
      /* stream will catch up */
    }
    toast("工作模式：" + want + "（中途切换可能搅乱工具与原则，换形态优先 /new）");
  } catch (e) {
    toast("切换模式失败：" + e.message);
  }
}

function pickMode() {
  const cur = (state.snapshot && state.snapshot.mode) || "coding";
  openListSheet(
    "工作模式",
    MODE_ORDER.map((m) => ({
      label: m,
      note: m === "coding" ? "写代码" : m === "general" ? "通用" : "推导 / math",
      current: m === cur,
      run: () => setMode(m),
    })),
  );
}

/* on/off flags: an explicit word wins, otherwise flip what is there now. */
async function setToggle(key, arg, label) {
  const cur = !!(state.snapshot && state.snapshot[key]);
  const on = arg === "on" ? true : arg === "off" ? false : !cur;
  try {
    await setConfig({ [key]: on }, label + (on ? "：开" : "：关"));
    if (key === "show_thinking") state.showThinking = on;
    paint();
  } catch (e) {
    toast("设置失败：" + e.message);
  }
}

/* Details is a browser preference, not an engine setting (the TUI has no
 * notion of it), so it lives in localStorage like the theme. */
function setDetails(arg) {
  const on = arg === "on" ? true : arg === "off" ? false : !state.showDetails;
  state.showDetails = on;
  setPref("hermit-details", on ? "1" : "0");
  toast("工具输出默认" + (on ? "展开" : "收起"));
  paint();
}

async function setEffort(level) {
  const ok = ["off", "low", "medium", "high", "max"];
  if (!level) {
    toast("推理强度：" + ((state.snapshot && state.snapshot.effort) || "—") + "（/effort " + ok.join("|") + "）");
    return;
  }
  if (!ok.includes(level)) return toast("推理强度只能是 " + ok.join(" / "));
  await setConfig({ effort: level }, "推理强度：" + level);
}

async function pickModel() {
  try {
    const r = await api.models();
    const list = (r && r.models) || [];
    if (!list.length) return toast("没有可用模型");
    openListSheet(
      "选择模型",
      list.map((m) => ({
        label: m.id || m.name || String(m),
        note: m.label || "",
        current: (state.snapshot && state.snapshot.model) === (m.id || m.name),
        run: () => setConfig({ model: m.id || m.name }, "模型：" + (m.id || m.name)),
      })),
    );
  } catch (e) {
    toast("读取模型失败：" + e.message);
  }
}

/* ── one-off list sheet (models, diff files) ──────────────────────── */

function openListSheet(title, rows) {
  closeSheet();
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = title;
  dom.sheetTool.textContent = "";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;
  dom.sheetBody.style.whiteSpace = "normal";
  const body = dom.sheetBody;
  body.replaceChildren();
  for (const row of rows) {
    const b = el("button", "mx-button ghost list-row");
    b.type = "button";
    b.append(el("span", null, row.label));
    if (row.note) b.append(el("span", "faint", row.note));
    if (row.current) b.append(el("span", "list-current", "当前"));
    b.addEventListener("click", () => {
      closeSheet();
      row.run();
    });
    body.append(b);
  }
  const close = el("button", "mx-button", "关闭");
  close.type = "button";
  close.addEventListener("click", closeSheet);
  dom.sheetActions.replaceChildren(close);
  state.pending = null;
}

async function showDiff(path) {
  try {
    const d = await api.diff(path);
    if (!d || !d.diff) return toast("没有未提交的改动");
    dom.layer.hidden = false;
    dom.sheetTitle.textContent = "工作区改动";
    dom.sheetTool.textContent = (d.files || []).map((f) => f.status + " " + f.path).join("\n");
    dom.sheetPreview.hidden = false;
    dom.sheetPreview.textContent = d.diff;
    dom.sheetBody.replaceChildren();
    dom.sheetBody.style.whiteSpace = "normal";
    dom.sheetTimer.hidden = true;
    const close = el("button", "mx-button", "关闭");
    close.type = "button";
    close.addEventListener("click", closeSheet);
    dom.sheetActions.replaceChildren(close);
  } catch (e) {
    toast("读取 diff 失败：" + e.message);
  }
}

/* The right panel's file list: `git status --short` for the workspace, one
 * row per changed file, and a click opens that file's diff. A workspace that
 * is not a git repo (or has no changes) hides the whole section instead of
 * saying "0 files" forever. Called at boot and after a workspace switch. */
function countDiffLines(text) {
  let add = 0;
  let del = 0;
  if (!text) return { add, del };
  for (const line of text.split("\n")) {
    if (line.startsWith("+++") || line.startsWith("---")) continue;
    if (line.startsWith("+")) add++;
    else if (line.startsWith("-")) del++;
  }
  return { add, del };
}

async function refreshFileList(opts) {
  const afterTurn = !!(opts && opts.afterTurn);
  let d;
  try {
    d = await api.diff();
  } catch {
    state.fileCount = 0;
    state.filePaths = [];
    state.fileRows = [];
    state.lastDiff = null;
    if (dom.files) dom.files.replaceChildren(el("span", "faint", "没有未提交的改动"));
    paintPulseStrip();
    return;
  }
  const files = (d && d.files) || [];
  state.fileCount = files.length;
  state.filePaths = files.map((f) => f.path);
  state.fileRows = files;
  state.lastDiff = d;
  if (!d || !d.git || !files.length) {
    if (dom.files) dom.files.replaceChildren(el("span", "faint", "没有未提交的改动"));
    paintPulseStrip();
    return;
  }
  const frag = document.createDocumentFragment();
  for (const f of files) {
    const row = el("button", "diff-file");
    row.type = "button";
    row.title = f.status + " " + f.path;
    const code = (f.status || "  ").trim();
    row.append(el("span", "diff-stat " + (code.startsWith("D") ? "diff-del" : code.startsWith("A") || code === "??" ? "diff-add" : ""), code || "M"));
    row.append(el("span", "diff-name", f.path));
    row.addEventListener("click", () => showDiff(f.path));
    frag.append(row);
  }
  if (dom.files) dom.files.replaceChildren(frag);
  paintPulseStrip();
  if (afterTurn && files.length) appendChangeCard(d, files);
}

/** Tool-card style change summary in the transcript (Harness-like, not KPI). */
function appendChangeCard(d, files) {
  const { add, del } = countDiffLines(d && d.diff);
  const card = el("div", "change-card");
  card.dataset.kind = "changes";
  const head = el("button", "change-card-head");
  head.type = "button";
  const title = el("span", null, "已改 " + files.length + " 个文件");
  const stat = el("span", "change-card-stat");
  if (add || del) {
    if (add) {
      const a = el("span", "add", "+" + add);
      stat.append(a);
    }
    if (del) {
      if (add) stat.append(document.createTextNode(" "));
      stat.append(el("span", "del", "-" + del));
    }
  } else {
    stat.textContent = "查看 diff";
  }
  head.append(title, stat);
  const body = el("div", "change-card-body");
  body.hidden = true;
  for (const f of files.slice(0, 12)) {
    const row = el("button", "diff-file");
    row.type = "button";
    const code = (f.status || "  ").trim();
    row.append(el("span", "diff-stat " + (code.startsWith("D") ? "diff-del" : code.startsWith("A") || code === "??" ? "diff-add" : ""), code || "M"));
    row.append(el("span", "diff-name", f.path));
    row.addEventListener("click", (e) => {
      e.stopPropagation();
      showDiff(f.path);
    });
    body.append(row);
  }
  if (files.length > 12) {
    body.append(el("div", "faint", "…还有 " + (files.length - 12) + " 个"));
  }
  head.addEventListener("click", () => {
    body.hidden = !body.hidden;
  });
  card.append(head, body);
  dom.empty.hidden = true;
  dom.thread.append(card);
  if (state.stickBottom) {
    dom.thread.scrollTop = dom.thread.scrollHeight;
  }
}

/** Sheet that replaces the right panel when it is collapsed. */
function openPulseSheet() {
  const s = state.snapshot || {};
  const todos = (s.todo || "").split("\n").map((x) => x.trim()).filter(Boolean);
  closeSheet();
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = "本轮动态";
  dom.sheetTool.textContent = state.busy ? "运行中" : s.plan_mode ? "计划模式" : "就绪";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;
  dom.sheetBody.style.whiteSpace = "normal";
  const body = dom.sheetBody;
  body.replaceChildren();

  body.append(el("div", "setup-label", "任务"));
  if (todos.length) {
    for (const line of todos) {
      const done = /^\[?[x✓]\]?/i.test(line) || line.startsWith("✓");
      const item = el("div", "todo-item");
      item.dataset.done = done ? "true" : "false";
      item.append(
        el("span", "todo-box", done ? "✓" : "○"),
        el("span", null, line.replace(/^\[?[ x✓]\]?\s*/i, "")),
      );
      body.append(item);
    }
  } else {
    body.append(el("div", "faint", "没有进行中的任务"));
  }

  body.append(el("div", "setup-label", "文件改动"));
  if (state.filePaths.length) {
    for (const path of state.filePaths) {
      const row = el("button", "diff-file");
      row.type = "button";
      row.append(el("span", "diff-name", path));
      row.addEventListener("click", () => showDiff(path));
      body.append(row);
    }
  } else {
    body.append(el("div", "faint", "没有未提交的改动"));
  }

  const panel = el("button", "mx-button ghost", "打开右侧面板");
  panel.type = "button";
  panel.addEventListener("click", () => {
    closeSheet();
    if (widePanel()) {
      document.documentElement.classList.remove("no-panel");
      setPref("hermit-panel", "1");
      syncLayout();
      paintPulseStrip();
    } else {
      openDrawer("panel");
    }
  });
  const close = el("button", "mx-button", "关闭");
  close.type = "button";
  close.addEventListener("click", closeSheet);
  dom.sheetActions.replaceChildren(panel, close);
  state.pending = null;
}

/* ── the forge ────────────────────────────────────────────────────── */

/* A spec is the whole app: label, state and the UI tree. The starter below is
 * a working counter — small enough to read, complete enough that "forge it
 * unchanged" produces something that launches and responds. */
const FORGE_STARTER = `{
  "id": "hello",
  "label": "Hello",
  "versionCode": 1,
  "state": { "count": 0, "name": "" },
  "screen": {
    "type": "scroll", "pad": 20, "gap": 14,
    "children": [
      { "type": "text", "text": "Hello", "size": 26, "bold": true },
      { "type": "text", "text": "Tapped {count} times", "color": "#9aa" },
      { "type": "button", "text": "+1",
        "action": { "do": "set", "key": "count", "value": "1" } },
      { "type": "divider" },
      { "type": "field", "bind": "name", "hint": "Your name" },
      { "type": "text", "text": "Hi, {name}" }
    ]
  }
}`;

/** A draft survives a reload: losing a half-written tree to an accidental
 *  refresh is the kind of thing that stops people using the feature. */
const FORGE_DRAFT = "hermit-forge-draft";

function forgeDraft() {
  try {
    return localStorage.getItem(FORGE_DRAFT) || FORGE_STARTER;
  } catch {
    return FORGE_STARTER;
  }
}

function setForgeDraft(text) {
  try {
    localStorage.setItem(FORGE_DRAFT, text);
  } catch {
    /* private mode: the textarea still holds it */
  }
}

function humanBytes(n) {
  n = Number(n) || 0;
  if (n < 1024) return n + " B";
  if (n < 1024 * 1024) return (n / 1024).toFixed(0) + " KB";
  return (n / 1024 / 1024).toFixed(1) + " MB";
}

/** The panel section: the template path (or the reason there is none) and
 *  every app already forged. Built fresh on each refresh — the list is small
 *  and a stale row that no longer has an APK is worse than a re-render. */
async function refreshForge() {
  let d;
  try {
    d = await api.forge();
  } catch {
    if (dom.forgeSec) dom.forgeSec.hidden = true;
    return;
  }
  if (!dom.forgeSec || !d) return;
  const apps = d.apps || [];
  const meta = document.createDocumentFragment();
  if (!d.ready) {
    meta.append(
      el("div", "faint", "找不到 shell 模板。先运行 scripts/build_shell.sh，"),
      el("div", "faint", "或用 --forge-shell / HERMIT_FORGE_SHELL 指定。"),
    );
  } else {
    const line = el("div", "forge-path faint", d.shell);
    line.title = d.shell;
    meta.append(line);
  }
  dom.forgeMeta.replaceChildren(meta);

  const frag = document.createDocumentFragment();
  for (const a of apps) {
    const row = el("div", "forge-app");
    const head = el("button", "forge-app-head");
    head.type = "button";
    head.title = a.sha256;
    head.append(el("span", "forge-app-label", a.label || a.id || "app"));
    head.append(el("span", "forge-app-size faint", humanBytes(a.bytes)));
    const acts = el("div", "forge-app-acts");
    const install = el("button", "mx-button ghost forge-x", "安装");
    install.type = "button";
    install.addEventListener("click", () => installForged(a, install));
    /* Deleting is about the store, not the phone: it removes the APK the
     * forge produced, so a spec that is no longer wanted stops taking up a
     * directory. Uninstalling an app that is already on the device is the
     * platform's own dialog — the app's `uninstall` action opens it. */
    const remove = el("button", "mx-button ghost forge-x", "删除");
    remove.type = "button";
    remove.addEventListener("click", () => deleteForged(a, remove));
    acts.append(install, remove);
    row.append(head, acts);
    frag.append(row);
  }
  if (!apps.length)
    frag.append(el("div", "faint", "还没有锻造过应用。"));
  dom.forgeApps.replaceChildren(frag);
  dom.forgeSec.hidden = false;
}

async function installForged(app, button) {
  button.disabled = true;
  const was = button.textContent;
  button.textContent = "安装中…";
  try {
    const r = await api.forgeInstall(app.sha256);
    /* Two hosts, two meanings of "installed": over adb the app is on the
     * device when this returns; in the phone's own app the file has only
     * been handed to the system installer, which is still asking. Saying
     * "已安装" there would be a lie the user finds out about. */
    const viaSystem = r && r.installer === "system";
    button.textContent = viaSystem ? "待确认" : "已安装";
    toast(viaSystem ? "请在系统安装器中确认 " + (app.label || app.id)
                    : "已安装 " + (app.label || app.id));
  } catch (e) {
    button.textContent = was;
    toast("安装失败：" + e.message);
  } finally {
    button.disabled = false;
    setTimeout(() => {
      if (button.textContent === "已安装" || button.textContent === "待确认")
        button.textContent = was;
    }, 4000);
  }
}

/** Remove one forged app from the store. A pinned app is refused by the
 *  store (its gc root means something still refers to it), and the server's
 *  message is what the toast shows. */
async function deleteForged(app, button) {
  button.disabled = true;
  const was = button.textContent;
  button.textContent = "删除中…";
  try {
    await api.forgeDelete(app.sha256);
    toast("已删除 " + (app.label || app.id));
    await refreshForge();
  } catch (e) {
    button.textContent = was;
    toast("删除失败：" + e.message);
  } finally {
    button.disabled = false;
  }
}

/** The forge sheet: a spec editor, a build button and the last result. The
 *  sheet is the loop's other half — the panel lists what exists, this makes
 *  something that does. */
function openForge() {
  dom.layer.hidden = false;
  dom.sheetTitle.textContent = "锻造应用";
  dom.sheetTool.textContent = "spec (JSON) — id / label / versionCode / state / screen";
  dom.sheetPreview.hidden = true;
  dom.sheetTimer.hidden = true;
  dom.sheetBody.style.whiteSpace = "normal";
  const body = dom.sheetBody;
  body.replaceChildren();

  const area = el("textarea", "mx-field forge-spec");
  area.value = forgeDraft();
  area.spellcheck = false;
  area.rows = 16;
  area.addEventListener("change", () => setForgeDraft(area.value));
  body.append(area);

  const note = el("div", "faint forge-note", "");
  body.append(note);

  const build = el("button", "mx-button", "锻造");
  build.type = "button";
  build.addEventListener("click", async () => {
    let spec;
    try {
      spec = JSON.parse(area.value);
    } catch (e) {
      note.textContent = "JSON 有误：" + e.message;
      return;
    }
    setForgeDraft(area.value);
    build.disabled = true;
    build.textContent = "锻造中…";
    note.textContent = "";
    try {
      const r = await api.forgeBuild(spec);
      note.textContent = `${r.cached ? "已存在" : "已锻造"} · ${r.package} · ${humanBytes(r.bytes)}`;
      await refreshForge();
    } catch (e) {
      note.textContent = "锻造失败：" + e.message;
    } finally {
      build.disabled = false;
      build.textContent = "锻造";
    }
  });

  const close = el("button", "mx-button ghost", "关闭");
  close.type = "button";
  close.addEventListener("click", closeSheet);
  dom.sheetActions.replaceChildren(build, close);
  state.pending = null;
}

/* ── actions on a message ─────────────────────────────────────────── */

/** The last assistant block, which is what copy/retry/edit act on. */
function lastBot() {
  for (let i = tr.blocks.length - 1; i >= 0; i--) {
    if (tr.blocks[i].kind === "bot") return tr.blocks[i];
  }
  return null;
}

async function copyLast() {
  const b = lastBot();
  if (!b) return toast("还没有回答");
  try {
    await navigator.clipboard.writeText(b.text || "");
    toast("已复制");
  } catch {
    /* A WebView without clipboard permission: select the text so the user can
     * copy it with the platform's own gesture instead of failing silently. */
    toast("复制失败，请长按选择");
  }
}

/** Put the last question back in the composer, ready to change and resend. */
function editLast() {
  for (let i = tr.blocks.length - 1; i >= 0; i--) {
    const b = tr.blocks[i];
    if (b.kind === "user") {
      dom.input.value = b.text || "";
      autosize();
      dom.input.focus();
      return;
    }
  }
  toast("没有可编辑的提问");
}

async function runAction(act) {
  if (state.busy && act !== "copy") return toast("这一轮还在运行");
  if (act === "copy") return copyLast();
  if (act === "retry") {
    try {
      await api.retry();
    } catch (e) {
      toast(e.status === 409 ? "没有可重来的轮次" : "重新生成失败：" + e.message);
    }
    return;
  }
  if (act === "edit") editLast();
}

async function exportMd() {
  const id = state.snapshot && state.snapshot.session;
  if (!id) return toast("还没有会话");
  try {
    const text = await api.exportMd();
    if (!text) return toast("导出失败：会话是空的");
    const blob = new Blob([text], { type: "text/markdown" });
    const a = document.createElement("a");
    a.href = URL.createObjectURL(blob);
    a.download = (sessionTitle(id) || "session") + ".md";
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 4000);
    toast("已导出 " + a.download);
  } catch (e) {
    toast("导出失败：" + e.message);
  }
}

async function undo() {
  try {
    /* the route answers a plain-text report, so req() hands back {raw} */
    const r = await api.undo();
    const report = r && typeof r === "object" ? r.raw || "" : String(r || "");
    toast(report || "已撤销");
  } catch (e) {
    toast(e.status === 409 ? "没有可撤销的写入" : "撤销失败：" + e.message);
  }
}

async function compact() {
  if (state.busy) return toast("这一轮还在运行");
  try {
    await api.compact();
    toast("已压缩上下文");
  } catch (e) {
    toast("压缩失败：" + e.message);
  }
}

/* ── the `/` menu ─────────────────────────────────────────────────── */

/* Index into the filtered list; -1 means the composer's own text is intact. */
let slashPick = 0;

function slashItems() {
  const p = commandPrefix(dom.input.value);
  return p ? matchCommands(CMDS, p.name) : [];
}

function paintSlash() {
  const items = slashItems();
  if (!items.length) {
    dom.slash.hidden = true;
    dom.slash.replaceChildren();
    slashPick = 0;
    return;
  }
  if (slashPick >= items.length) slashPick = 0;
  const frag = document.createDocumentFragment();
  /* Every match is painted: the menu scrolls (max-height in style.css), and
   * the picked row is scrolled back into view below. Capping the list at the
   * number that fits would leave the arrow keys walking through rows nobody
   * can see. */
  items.forEach((c, i) => {
    const row = el("button", "slash-row");
    row.type = "button";
    row.setAttribute("role", "option");
    row.setAttribute("aria-selected", i === slashPick ? "true" : "false");
    row.append(el("span", "slash-name", "/" + c.name));
    row.append(el("span", "slash-help", c.help));
    if (c.args && c.args.length) row.append(el("span", "slash-args", c.args.join("|")));
    row.addEventListener("mousedown", (e) => e.preventDefault()); /* keep focus */
    row.addEventListener("click", () => runSlash(c));
    frag.append(row);
  });
  dom.slash.replaceChildren(frag);
  dom.slash.hidden = false;
  const picked = dom.slash.children[slashPick];
  if (picked) picked.scrollIntoView({ block: "nearest" });
}

function runSlash(cmd) {
  const p = commandPrefix(dom.input.value);
  dom.input.value = "";
  autosize();
  dom.slash.hidden = true;
  slashPick = 0;
  try {
    cmd.run(cmdCtx, p ? p.arg.trim() : "");
  } catch (e) {
    toast("命令失败：" + e.message);
  }
}

/* ── command palette ──────────────────────────────────────────────── */

let palettePick = 0;

function openPalette(prefix) {
  dom.palette.hidden = false;
  const input = $("palette-input");
  input.value = prefix || "/";
  palettePick = 0;
  paintPalette();
  input.focus();
  input.setSelectionRange(1, 1);
}

function closePalette() {
  dom.palette.hidden = true;
}

function paintPalette() {
  const input = $("palette-input");
  const q = input.value.replace(/^\//, "").trim();
  const items = matchCommands(CMDS, q);
  if (!items.length) {
    $("palette-list").replaceChildren(el("div", "faint", "没有匹配的命令"));
    return;
  }
  if (palettePick >= items.length) palettePick = 0;
  const frag = document.createDocumentFragment();
  items.forEach((c, i) => {
    const row = el("button", "palette-row");
    row.type = "button";
    row.setAttribute("role", "option");
    row.setAttribute("aria-selected", i === palettePick ? "true" : "false");
    row.append(el("span", "slash-name", "/" + c.name));
    row.append(el("span", "slash-help", c.help));
    row.addEventListener("click", () => {
      closePalette();
      try {
        c.run(cmdCtx, "");
      } catch (e) {
        toast("命令失败：" + e.message);
      }
    });
    frag.append(row);
  });
  $("palette-list").replaceChildren(frag);
}

/* ── composer ─────────────────────────────────────────────────────── */

function autosize() {
  const t = dom.input;
  t.style.height = "auto";
  t.style.height = Math.min(t.scrollHeight, 220) + "px";
}

/** A line beginning with a known command runs in the page, not on the model. */
function tryCommand(text) {
  const parsed = parseCommand(text, CMDS);
  if (!parsed) return false;
  if (!parsed.cmd) {
    /* Unknown: keep the text so the user can see what they typed, and say how
     * to send it as a message instead. */
    toast("没有 /" + parsed.name + " 这个命令（开头加个空格就是普通消息）");
    return true;
  }
  try {
    parsed.cmd.run(cmdCtx, parsed.arg);
  } catch (e) {
    toast("命令失败：" + e.message);
  }
  return true;
}

async function send() {
  const text = dom.input.value.trim();
  if (!text) return;
  /* A bare "/" with Enter is "show me everything", not a message. */
  if (text === "/") {
    dom.input.value = "";
    autosize();
    openPalette("/");
    return;
  }
  /* Commands run even mid-turn (the TUI does the same): /stop, /approval and
   * /thinking are exactly what one reaches for while a turn is running. */
  if (tryCommand(text)) {
    if (dom.input.value.trim() === text) {
      dom.input.value = "";
      autosize();
    }
    return;
  }
  /* A message typed mid-turn steers it instead of being dropped: the engine
   * stops the conflicting queued actions and applies the new instruction. */
  if (state.busy) {
    dom.input.value = "";
    autosize();
    try {
      await api.steer(text);
      toast("已发送新指令，正在调整…");
    } catch (e) {
      toast("发送失败：" + e.message);
      dom.input.value = text;
      autosize();
    }
    return;
  }
  dom.input.value = "";
  autosize();
  /* A skill picked from /extensions is the next turn's instruction set: the
   * engine inlines it, so the text becomes the task, not a plain message. */
  const skill = state.pendingSkill;
  if (skill) clearSkill();
  try {
    if (skill) await api.runSkill(skill, text);
    else await api.turn(text);
  } catch (e) {
    if (e.status === 409) toast("上一轮还在运行");
    else if (e.needKey) {
      dom.input.value = text;
      autosize();
      openSetup("先填一个 API key");
      return;
    } else toast("发送失败：" + e.message);
    dom.input.value = text;
    autosize();
    if (skill) runSkill(skill);
  }
}

async function cancel() {
  try {
    await api.cancel();
  } catch (e) {
    toast("取消失败：" + e.message);
  }
}

/* ── drawers ──────────────────────────────────────────────────────── */

function closeDrawers() {
  document.documentElement.classList.remove("rail-open", "panel-open");
  const scrim = document.querySelector(".scrim");
  if (scrim) scrim.remove();
  syncLayout();
}

function openDrawer(which) {
  closeDrawers();
  /* A narrow window reuses the rail/panel element: a no-rail remembered from
   * a wide window would otherwise keep the drawer invisible. The drawer
   * classes decide, so clear the other state first. */
  document.documentElement.classList.remove(which === "rail" ? "no-rail" : "no-panel");
  document.documentElement.classList.add(which === "rail" ? "rail-open" : "panel-open");
  const scrim = el("div", "scrim");
  scrim.addEventListener("click", closeDrawers);
  document.body.append(scrim);
  syncLayout();
}

/* Above 1180px the rail is a column, not a drawer: the same button must
 * collapse it into the grid (and remember that), or the click does nothing.
 * The panel's own drawer form starts at 900px. */
const wideRail = () => !matchMedia("(max-width: 1180px)").matches;
const widePanel = () => !matchMedia("(max-width: 900px)").matches;

function toggleRail() {
  const h = document.documentElement;
  if (!wideRail()) {
    if (h.classList.contains("rail-open")) closeDrawers();
    else openDrawer("rail");
    return;
  }
  h.classList.toggle("no-rail");
  setPref("hermit-rail", h.classList.contains("no-rail") ? "0" : "1");
  syncLayout();
}

function togglePanel() {
  const h = document.documentElement;
  if (!widePanel()) {
    if (h.classList.contains("panel-open")) closeDrawers();
    else openDrawer("panel");
    return;
  }
  h.classList.toggle("no-panel");
  setPref("hermit-panel", h.classList.contains("no-panel") ? "0" : "1");
  syncLayout();
}

/** The side buttons and the two close buttons say whether their column is
 *  showing, so a collapsed column never looks like a dead control. */
function syncLayout() {
  if (!dom.railOpen || !dom.panelBtn) return;
  const h = document.documentElement;
  const railShown = wideRail()
    ? !h.classList.contains("no-rail")
    : h.classList.contains("rail-open");
  const panelShown = widePanel()
    ? !h.classList.contains("no-panel")
    : h.classList.contains("panel-open");
  dom.railOpen.setAttribute("aria-expanded", railShown ? "true" : "false");
  dom.railOpen.title = railShown ? "收起会话栏 (Ctrl+B)" : "会话列表 (Ctrl+B)";
  dom.panelBtn.setAttribute("aria-expanded", panelShown ? "true" : "false");
  dom.panelBtn.title = panelShown ? "收起面板 (Ctrl+J)" : "展开面板 (Ctrl+J)";
  if (dom.railClose) dom.railClose.title = wideRail() ? "收起会话栏 (Ctrl+B)" : "关闭会话栏";
  if (dom.panelClose) dom.panelClose.title = widePanel() ? "收起面板 (Ctrl+J)" : "关闭面板";
  paintPulseStrip();
}

/* ── wiring ───────────────────────────────────────────────────────── */

dom.input.addEventListener("input", () => {
  autosize();
  slashPick = 0;
  paintSlash();
});
dom.input.addEventListener("keydown", (e) => {
  const menu = !dom.slash.hidden;
  if (menu && (e.key === "ArrowDown" || e.key === "ArrowUp")) {
    const items = slashItems();
    e.preventDefault();
    slashPick = (slashPick + (e.key === "ArrowDown" ? 1 : -1) + items.length) % items.length;
    paintSlash();
    return;
  }
  if (menu && (e.key === "Tab" || (e.key === "Enter" && !e.shiftKey && !e.isComposing))) {
    /* Tab completes, Enter runs the highlighted entry: the docs promise both. */
    e.preventDefault();
    const items = slashItems();
    if (items[slashPick]) {
      if (e.key === "Tab") {
        dom.input.value = "/" + items[slashPick].name + " ";
        autosize();
        dom.slash.hidden = true;
      } else {
        runSlash(items[slashPick]);
      }
    }
    return;
  }
  if (menu && e.key === "Escape") {
    e.preventDefault();
    dom.slash.hidden = true;
    return;
  }
  if (e.key === "Enter" && !e.shiftKey && !e.isComposing) {
    e.preventDefault();
    send();
  }
});
dom.send.addEventListener("click", () => {
  if (dom.send.dataset.mode === "stop") cancel();
  else send();
});

dom.newSession.addEventListener("click", newSession);
if (dom.wsAdd) dom.wsAdd.addEventListener("click", () => openWorkspace());
if (dom.wsSearchToggle && dom.railSearch) {
  dom.wsSearchToggle.addEventListener("click", () => {
    const open = dom.railSearch.hidden;
    dom.railSearch.hidden = !open;
    dom.wsSearchToggle.setAttribute("aria-expanded", open ? "true" : "false");
    if (open) {
      dom.sessionFilter.focus();
      dom.sessionFilter.select();
    } else {
      state.filter = "";
      dom.sessionFilter.value = "";
      paintWorkspaceTree();
    }
  });
}
dom.railClose.addEventListener("click", toggleRail);
dom.railOpen.addEventListener("click", toggleRail);
dom.panelBtn.addEventListener("click", togglePanel);
if (dom.termBtn) dom.termBtn.addEventListener("click", () => openTerm());
if (dom.ptyClose) dom.ptyClose.addEventListener("click", () => closeTerm(true));
if (dom.ptyRestart) dom.ptyRestart.addEventListener("click", () => restartPty());
if (dom.ptyLayer) {
  dom.ptyLayer.addEventListener("click", (e) => {
    if (e.target === dom.ptyLayer) closeTerm(false);
  });
}
window.addEventListener("resize", () => {
  if (!dom.ptyLayer || dom.ptyLayer.hidden || !state.pty.term || !state.pty.id) return;
  const size = state.pty.term.measure();
  state.pty.term.resize(size.cols, size.rows);
  api.ptyResize(state.pty.id, size.cols, size.rows).catch(() => {});
});
dom.panelClose.addEventListener("click", togglePanel);
dom.themeBtn.addEventListener("click", toggleTheme);

/* ── ⋯ menu ───────────────────────────────────────────────────────── */

/* The three sheets that used to have no entry point at all. Anchored under
 * the button with a fixed box, so it clears both the top bar and the safe
 * area on a phone without changing layout. */
function openMoreMenu() {
  const r = dom.moreBtn.getBoundingClientRect();
  dom.moreMenu.hidden = false;
  const w = dom.moreMenu.offsetWidth;
  const left = Math.max(8, Math.min(r.right - w, window.innerWidth - w - 8));
  dom.moreMenu.style.left = left + "px";
  dom.moreMenu.style.top = r.bottom + 6 + "px";
  dom.moreMenu.querySelector("button").focus();
}

function closeMoreMenu() {
  dom.moreMenu.hidden = true;
}

dom.moreBtn.addEventListener("click", (e) => {
  e.stopPropagation();
  if (dom.moreMenu.hidden) openMoreMenu();
  else closeMoreMenu();
});

dom.moreMenu.addEventListener("click", (e) => {
  const b = e.target.closest("button[data-act]");
  if (!b) return;
  closeMoreMenu();
  const act = b.dataset.act;
  if (act === "settings") openSettings();
  else if (act === "permissions") openPermissions();
  else if (act === "extensions") openExtensions();
  else if (act === "workspace") openWorkspace();
  else if (act === "task") openTask();
  else if (act === "term") openTerm();
  else if (act === "provider") openSetup("");
  else if (act === "theme") toggleTheme();
  else if (act === "init") initWorkspace();
  else if (act === "about") openUpdate();
  else if (act === "palette") openPalette("/");
});

document.addEventListener("click", (e) => {
  if (dom.moreMenu.hidden) return;
  if (e.target.closest("#more-menu") || e.target.closest("#more-btn")) return;
  closeMoreMenu();
});

dom.moreMenu.addEventListener("keydown", (e) => {
  if (e.key === "Escape") {
    closeMoreMenu();
    dom.moreBtn.focus();
  }
});

dom.skillOff.addEventListener("click", clearSkill);

/* The forge panel's two entry points: the list is refreshable from the sheet
 * (a build changes it) and "锻造一个应用…" opens the editor. */
if (dom.forgeOpen) dom.forgeOpen.addEventListener("click", () => openForge());

dom.sessionFilter.addEventListener("input", () => {
  state.filter = dom.sessionFilter.value;
  paintSessions();
});

dom.approvalChip.addEventListener("click", () => setApproval());
if (dom.sandboxChip) {
  dom.sandboxChip.addEventListener("click", () => openSettings());
}
if (dom.seatPlan) {
  dom.seatPlan.addEventListener("click", (e) => {
    const opt = e.target.closest(".seat-seg-opt");
    if (opt && opt.dataset.value) {
      setPlanMode(opt.dataset.value === "plan");
      return;
    }
    togglePlanMode();
  });
}
if (dom.seatMode) {
  dom.seatMode.addEventListener("click", () => pickMode());
}
if (dom.seatModel) {
  dom.seatModel.addEventListener("click", () => pickModel());
}
if (dom.seatCtx) {
  dom.seatCtx.addEventListener("click", () => openPulseSheet());
}
if (dom.pulseStrip) {
  dom.pulseStrip.addEventListener("click", () => openPulseSheet());
}
dom.topbarMeta.addEventListener("click", (e) => {
  const g = e.target.closest(".gauge[data-clickable]");
  if (!g) return;
  const kind = g.dataset.kind;
  if (kind === "plan" || kind === "build") {
    togglePlanMode();
  } else if (kind === "mode") {
    pickMode();
  } else if (kind === "model") {
    pickModel();
  }
});

/* ── image attachments ────────────────────────────────────────────── */

/* api.attach carries bytes; the native bridge sends them base64 (see api.js),
 * so this is one call either way. The reply is just {ok:true} — the names live
 * in /api/state's pending_images, which is also what a reload would show, so
 * the thumbnails are rebuilt from there rather than from the upload reply. */
async function uploadFiles(files) {
  let added = 0;
  for (const f of files) {
    if (!f.type.startsWith("image/")) {
      toast("只能添加图片");
      continue;
    }
    try {
      await api.attach(f, f.name);
      added++;
    } catch (e) {
      toast("添加失败：" + e.message);
    }
  }
  if (added) await refreshPending();
}

/** Rebuild the composer's thumbnails from the engine's pending list. */
async function refreshPending() {
  let imgs = [];
  try {
    const s = await api.state();
    imgs = (s && s.pending_images) || [];
    applyState(s);
  } catch {
    return;
  }
  dom.pendingImages.replaceChildren();
  if (!imgs.length) {
    dom.pendingImages.hidden = true;
    return;
  }
  for (const it of imgs) pushPending(it);
  dom.pendingImages.hidden = false;
  autosize();
}

/* A pending image arrives as {label, rel} (current engines) or as a plain
 * description string (an older one); the label is what a person reads, the rel
 * is what <img src> needs. */
function pushPending(item) {
  const rel = typeof item === "string" ? "" : item.rel || "";
  const label = typeof item === "string" ? item : item.label || rel;
  const wrap = el("div", "pending-thumb");
  wrap.dataset.name = rel || label;
  wrap.title = label;
  const frame = el("div", "pending-thumb-frame");
  if (rel) {
    const img = document.createElement("img");
    img.src = "/api/attach/" + rel.replace(/^\/+/, "");
    img.alt = label;
    frame.append(img);
  } else {
    /* Nothing to fetch: show the description rather than a broken image. */
    frame.append(el("span", "pending-label", label));
  }
  const x = el("button", null, "×");
  x.type = "button";
  x.title = "移除";
  x.setAttribute("aria-label", "移除这张图片");
  x.addEventListener("click", async () => {
    try {
      await api.attachClear();
    } catch {
      /* already gone */
    }
    await refreshPending();
  });
  wrap.append(frame, x);
  dom.pendingImages.append(wrap);
}

dom.attachBtn.addEventListener("click", () => dom.fileInput.click());
dom.fileInput.addEventListener("change", () => {
  const files = [...dom.fileInput.files];
  dom.fileInput.value = "";
  if (files.length) uploadFiles(files);
});

/* Paste and drop are how a desktop user adds a screenshot; a phone uses the
 * button above. Both end in the same uploadFiles(). */
dom.input.addEventListener("paste", (e) => {
  const files = [...(e.clipboardData ? e.clipboardData.files : [])];
  if (files.length) {
    e.preventDefault();
    uploadFiles(files);
  }
});
document.addEventListener("dragover", (e) => {
  if (e.dataTransfer && [...e.dataTransfer.types].includes("Files")) e.preventDefault();
});
document.addEventListener("drop", (e) => {
  const files = [...(e.dataTransfer ? e.dataTransfer.files : [])];
  if (!files.length) return;
  e.preventDefault();
  uploadFiles(files);
});

/* ── message actions ──────────────────────────────────────────────── */

/* One bar, appended to the end of the LAST answer — the one copy/retry/edit
 * actually act on (the routes take the latest turn, not the hovered bubble).
 * It sits in the flow, so it never covers prose, and it says what each button
 * does in words instead of leaving three unexplained labels floating. */
let actionsBot = null;

function showActions(botNode) {
  if (!botNode) {
    dom.actions.hidden = true;
    actionsBot = null;
    return;
  }
  actionsBot = botNode;
  botNode.append(dom.actions); /* a node has one parent: this moves it */
  dom.actions.hidden = false;
}

/* After every turn (and after a history rebuild) the last answer gets the bar.
 * While a turn runs there is nothing to act on yet, so it stays hidden. */
function parkActionsOnLast() {
  if (state.busy) {
    showActions(null);
    return;
  }
  const bots = dom.thread.querySelectorAll(".turn-bot");
  if (bots.length) showActions(bots[bots.length - 1]);
  else showActions(null);
}

dom.actions.addEventListener("click", (e) => {
  const b = e.target.closest("button[data-act]");
  if (b) runAction(b.dataset.act);
});

/* ── command palette wiring ───────────────────────────────────────── */

$("palette-input").addEventListener("input", () => {
  palettePick = 0;
  paintPalette();
});
$("palette-input").addEventListener("keydown", (e) => {
  const items = matchCommands(CMDS, $("palette-input").value.replace(/^\//, "").trim());
  if (e.key === "ArrowDown" || e.key === "ArrowUp") {
    e.preventDefault();
    if (!items.length) return;
    palettePick = (palettePick + (e.key === "ArrowDown" ? 1 : -1) + items.length) % items.length;
    paintPalette();
    const row = $("palette-list").children[palettePick];
    if (row) row.scrollIntoView({ block: "nearest" });
    return;
  }
  if (e.key === "Enter") {
    e.preventDefault();
    const c = items[palettePick];
    if (!c) return;
    closePalette();
    try {
      c.run(cmdCtx, "");
    } catch (err) {
      toast("命令失败：" + err.message);
    }
  }
});
dom.palette.addEventListener("click", (e) => {
  /* clicking the scrim closes, clicking the sheet does not */
  if (e.target === dom.palette) closePalette();
});

document.addEventListener("keydown", (e) => {
  const meta = e.ctrlKey || e.metaKey;

  /* Ctrl+P / Ctrl+K first: they must work from the composer, where a plain
   * letter would be text. */
  if (meta && (e.key === "p" || e.key === "P")) {
    e.preventDefault();
    if (dom.palette.hidden) openPalette("/");
    else closePalette();
    return;
  }
  if (meta && (e.key === "k" || e.key === "K")) {
    e.preventDefault();
    toggleRail();
    return;
  }
  if (meta && (e.key === "b" || e.key === "B")) {
    e.preventDefault();
    toggleRail();
    return;
  }
  if (meta && (e.key === "j" || e.key === "J")) {
    e.preventDefault();
    togglePanel();
    return;
  }
  /* Shift+Tab cycles approval from anywhere, like the TUI's key. */
  if (e.key === "Tab" && e.shiftKey) {
    e.preventDefault();
    setApproval();
    return;
  }
  if (e.key === "F1" || (e.key === "?" && e.target === document.body)) {
    e.preventDefault();
    openPalette("/");
    return;
  }

  if (e.key === "Escape") {
    if (dom.ptyLayer && !dom.ptyLayer.hidden) {
      closeTerm(false);
      return;
    }
    if (rowMenu) {
      closeRowMenu();
      return;
    }
    if (!dom.moreMenu.hidden) {
      closeMoreMenu();
      dom.moreBtn.focus();
      return;
    }
    if (!dom.palette.hidden) {
      closePalette();
      return;
    }
    if (!dom.lightbox.hidden) {
      dom.lightbox.hidden = true;
      return;
    }
    if (!dom.slash.hidden) {
      dom.slash.hidden = true;
      return;
    }
    if (!dom.layer.hidden) {
      if (!state.pending) closeSheet();
      else if (state.pending.kind === "ask") answerQuestion(state.pending.id, "", true);
      else answerPermission(state.pending.id, 0);
      return;
    }
    if (document.documentElement.classList.contains("rail-open") || document.documentElement.classList.contains("panel-open")) {
      closeDrawers();
      return;
    }
    if (state.busy) cancel();
  }
});

/* image lightbox */
dom.thread.addEventListener("click", (e) => {
  const img = e.target.closest(".turn-bot img, .attach-row img");
  if (!img) return;
  dom.lightboxImg.src = img.src;
  dom.lightbox.hidden = false;
});

dom.lightbox.addEventListener("click", () => {
  dom.lightbox.hidden = true;
});

/* boot */
(async function boot() {
  applyTheme(document.documentElement.dataset.miuixTheme || pref("hermit-theme", "dark"));
  /* Ctrl+B / Ctrl+J are remembered per browser, like the theme. */
  {
    const q = new URLSearchParams(location.search);
    if (q.get("side") === "0" || (q.get("side") !== "1" && pref("hermit-rail", "1") === "0")) {
      document.documentElement.classList.add("no-rail");
    }
    /* Conversation-first: panel starts collapsed unless URL/pref opens it. */
    if (q.get("panel") === "1") {
      document.documentElement.classList.remove("no-panel");
    } else if (q.get("panel") === "0" || pref("hermit-panel", "0") === "0") {
      document.documentElement.classList.add("no-panel");
    }
  }
  state.showDetails = pref("hermit-details", "0") === "1";
  autosize();

  try {
    const s = await api.state();
    applyState(s);
    /* A reload must not lose an image the user already added. */
    if (s && s.pending_images && s.pending_images.length) await refreshPending();
    /* A fresh install has no key and no way to be told otherwise — the
     * engine boots keyless exactly so this sheet can open. */
    if (s && !s.key_set) openSetup("先填一个 API key");
  } catch (e) {
    if (e.status === 401) toast("需要 token：在地址栏加上 #token=…");
    else toast("连不上引擎：" + e.message);
  }
  await loadSessions();
  /* Subscribe before taking the snapshot: the stream starts at the engine's
   * head, and everything it delivers while the snapshot is in flight is
   * buffered and applied only if the snapshot does not already have it. The
   * other order loses whatever happened in between -- half a running answer,
   * its question, and all of the beginning of the turn. */
  openEventStream({
    onEvent: handleEvent,
    onOpen: () => setConn("open"),
    onClose: () => setConn("retry"),
  });
  await resync();

  /* No setConn("retry") here: openEventStream() has already reported the
   * stream's real state. Overwriting it pinned the dot on "重连中…" forever
   * on the native host, whose poll loop only calls onOpen once. */

  /* the panel's file list is optional: a repo without git just hides it */
  refreshFileList();

  /* Same for the forge: a server started without a shell template hides the
   * section instead of offering a button that cannot work. */
  refreshForge();

  /* /thinking and /details come from the engine's settings, so the page
   * starts the way the TUI would. */
  api
    .settings()
    .then((s) => {
      if (!s) return;
      state.showDetails = !!(s.details || s.show_details);
    })
    .catch(() => {});

  dom.input.focus();
})();

/* Android FGS notification tap: the Activity may switch the open session
 * under us and call this instead of reloading the whole document. */
window.__hermitResume = async function hermitResume() {
  try {
    await loadSessions();
    await resync();
  } catch (e) {
    toast("恢复会话失败：" + (e && e.message ? e.message : e));
  }
};

window.addEventListener("beforeunload", () => {
  /* keep the token: the next load picks it up from localStorage */
});
