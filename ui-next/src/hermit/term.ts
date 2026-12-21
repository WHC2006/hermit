/** Lightweight VT emulator for the WebUI PTY panel.
 *
 * Supports a real cursor, scrollback, alternate screen, scroll regions,
 * DECAWM pending wrap, save/restore cursor, OSC skipping, CSI with private
 * prefixes, 256-color/truecolor SGR, CJK and combining character widths, and
 * per-line dirty rendering so high-volume output does not rebuild the DOM.
 */

const BASE16 = [
  "#1c1b22",
  "#eb6f92",
  "#9ccfd8",
  "#f6c177",
  "#31748f",
  "#c4a7e7",
  "#ebbcba",
  "#e0def4",
  "#6e6a86",
  "#eb6f92",
  "#9ccfd8",
  "#f6c177",
  "#31748f",
  "#c4a7e7",
  "#ebbcba",
  "#fffaf3",
];

const DEFAULT_FG = "#e0def4";
const DEFAULT_BG = "#0f0e14";
const HISTORY_MAX = 5000;

type Cell = {
  ch: string;
  fg: string | null;
  bg: string | null;
  bold: boolean;
  dim: boolean;
  underline: boolean;
  inverse: boolean;
  wideTail?: boolean;
};

type Row = {
  cells: Cell[];
  dirty: boolean;
};

type ScreenState = {
  rows: Row[];
  cx: number;
  cy: number;
  savedCx: number;
  savedCy: number;
  scrollTop: number;
  scrollBottom: number;
  wrapPending: boolean;
};

export type TermHandle = {
  el: HTMLPreElement;
  feed: (text: string) => void;
  resize: (c: number, r: number) => void;
  measure: () => { cols: number; rows: number };
  focus: () => void;
  reset: () => void;
  destroy: () => void;
  cols: number;
  rows: number;
  appCursor: boolean;
};

function blankCell(): Cell {
  return {
    ch: " ",
    fg: null,
    bg: null,
    bold: false,
    dim: false,
    underline: false,
    inverse: false,
  };
}

function cellWidth(cp: number): number {
  if (cp === 0) return 0;
  if (cp < 32 || (cp >= 0x7f && cp < 0xa0)) return 0;
  /* Combining marks and zero-width format characters. */
  if (
    (cp >= 0x0300 && cp <= 0x036f) ||
    (cp >= 0x0483 && cp <= 0x0489) ||
    (cp >= 0x0591 && cp <= 0x05bd) ||
    (cp >= 0x0610 && cp <= 0x061a) ||
    (cp >= 0x064b && cp <= 0x065f) ||
    (cp >= 0x1ab0 && cp <= 0x1aff) ||
    (cp >= 0x1dc0 && cp <= 0x1dff) ||
    (cp >= 0x20d0 && cp <= 0x20ff) ||
    (cp >= 0xfe00 && cp <= 0xfe0f) ||
    (cp >= 0xfe20 && cp <= 0xfe2f) ||
    cp === 0x200b ||
    cp === 0x200c ||
    cp === 0x200d ||
    cp === 0x2060
  )
    return 0;
  if (
    (cp >= 0x1100 && cp <= 0x115f) ||
    cp === 0x2329 ||
    cp === 0x232a ||
    (cp >= 0x2e80 && cp <= 0xa4cf && cp !== 0x303f) ||
    (cp >= 0xac00 && cp <= 0xd7a3) ||
    (cp >= 0xf900 && cp <= 0xfaff) ||
    (cp >= 0xfe10 && cp <= 0xfe19) ||
    (cp >= 0xfe30 && cp <= 0xfe6f) ||
    (cp >= 0xff00 && cp <= 0xff60) ||
    (cp >= 0xffe0 && cp <= 0xffe6) ||
    (cp >= 0x1f300 && cp <= 0x1faff) ||
    (cp >= 0x20000 && cp <= 0x3fffd)
  )
    return 2;
  return 1;
}

function xterm256(n: number): string {
  if (n < 0) n = 0;
  if (n < 16) return BASE16[n];
  if (n < 232) {
    const idx = n - 16;
    const levels = [0, 95, 135, 175, 215, 255];
    const r = levels[Math.floor(idx / 36) % 6];
    const g = levels[Math.floor(idx / 6) % 6];
    const b = levels[idx % 6];
    return `rgb(${r},${g},${b})`;
  }
  const v = 8 + (n - 232) * 10;
  return `rgb(${v},${v},${v})`;
}

function rgb(r: number, g: number, b: number): string {
  const c = (v: number) => Math.max(0, Math.min(255, v | 0));
  return `rgb(${c(r)},${c(g)},${c(b)})`;
}

function escapeHtml(s: string): string {
  return s.replace(
    /[&<>"']/g,
    (c) =>
      ({
        "&": "&amp;",
        "<": "&lt;",
        ">": "&gt;",
        '"': "&quot;",
        "'": "&#39;",
      })[c]!,
  );
}

export function createTerm(host: HTMLElement): TermHandle {
  const screen = document.createElement("pre");
  screen.className = "pty-screen";
  screen.setAttribute("role", "log");
  screen.setAttribute("aria-live", "polite");
  screen.tabIndex = 0;
  const historyEl = document.createElement("div");
  historyEl.className = "pty-history";
  const activeEl = document.createElement("div");
  activeEl.className = "pty-active";
  screen.appendChild(historyEl);
  screen.appendChild(activeEl);
  host.appendChild(screen);

  let cols = 80;
  let rows = 24;
  let cursorVisible = true;
  let autoWrap = true;
  let appCursor = false;
  let altActive = false;

  let fg: string | null = null;
  let bg: string | null = null;
  let bold = false;
  let dim = false;
  let underline = false;
  let inverse = false;

  let mainState: ScreenState = makeScreen();
  let altState: ScreenState | null = null;
  let active: ScreenState = mainState;

  let rowEls: HTMLDivElement[] = [];
  let lastCursorKey = "";
  let followBottom = true;
  let scheduled = false;
  let destroyed = false;

  /* Parser state. */
  let mode: "ground" | "esc" | "csi" | "osc" | "osc_esc" | "charset" =
    "ground";
  let csiBuf = "";

  function blankRow(): Row {
    const out = new Array<Cell>(cols);
    for (let i = 0; i < cols; i++) out[i] = blankCell();
    return { cells: out, dirty: true };
  }

  function makeScreen(): ScreenState {
    return {
      rows: Array.from({ length: rows }, () => blankRow()),
      cx: 0,
      cy: 0,
      savedCx: 0,
      savedCy: 0,
      scrollTop: 0,
      scrollBottom: rows - 1,
      wrapPending: false,
    };
  }

  function resetAttrs() {
    fg = bg = null;
    bold = dim = underline = inverse = false;
  }

  function fitRows(st: ScreenState) {
    while (st.rows.length < rows) st.rows.push(blankRow());
    if (st.rows.length > rows) st.rows.length = rows;
    for (const row of st.rows) {
      while (row.cells.length < cols) row.cells.push(blankCell());
      if (row.cells.length > cols) row.cells.length = cols;
      row.dirty = true;
    }
    if (st.scrollTop < 0) st.scrollTop = 0;
    if (st.scrollBottom >= rows) st.scrollBottom = rows - 1;
    if (st.scrollTop > st.scrollBottom) {
      st.scrollTop = 0;
      st.scrollBottom = rows - 1;
    }
    clampCursor(st);
  }

  function clampCursor(st: ScreenState = active) {
    if (st.cx < 0) st.cx = 0;
    if (st.cx > cols) st.cx = cols;
    if (st.cy < 0) st.cy = 0;
    if (st.cy >= rows) st.cy = rows - 1;
  }

  function buildActiveDom() {
    activeEl.innerHTML = "";
    rowEls = [];
    for (let y = 0; y < rows; y++) {
      const el = document.createElement("div");
      el.className = "pty-line";
      el.innerHTML = renderRow(active.rows[y], -1, false);
      active.rows[y].dirty = false;
      activeEl.appendChild(el);
      rowEls.push(el);
    }
    lastCursorKey = "";
    schedulePaint();
  }

  function markRow(y: number) {
    if (y >= 0 && y < active.rows.length) active.rows[y].dirty = true;
  }

  function markAll() {
    for (const r of active.rows) r.dirty = true;
  }

  /* --- row rendering ------------------------------------------------------ */

  function styleOf(cell: Cell, cursor: boolean): string {
    if (cursor) return "background:#e0def4;color:#0f0e14";
    let f = cell.fg;
    let b = cell.bg;
    if (cell.inverse) {
      const ff = f ?? DEFAULT_FG;
      const bb = b ?? DEFAULT_BG;
      f = bb;
      b = ff;
    }
    const parts: string[] = [];
    if (f) parts.push("color:" + f);
    if (b) parts.push("background:" + b);
    if (cell.bold) parts.push("font-weight:600");
    if (cell.dim) parts.push("opacity:.65");
    if (cell.underline) parts.push("text-decoration:underline");
    return parts.join(";");
  }

  function renderRow(row: Row, cursorX: number, showCursor: boolean): string {
    const cells = row.cells;
    let html = "";
    let run = "";
    let runStyle: string | null = null;
    let runCursor = false;
    const flush = () => {
      if (!run) return;
      if (runStyle) {
        html += `<span class="${runCursor ? "pty-cur " : ""}" style="${runStyle}">${escapeHtml(run)}</span>`;
      } else if (runCursor) {
        html += `<span class="pty-cur">${escapeHtml(run)}</span>`;
      } else {
        html += escapeHtml(run);
      }
      run = "";
      runStyle = null;
      runCursor = false;
    };
    for (let x = 0; x < cols; x++) {
      const cell = cells[x];
      if (cell.wideTail) continue;
      const isCur = showCursor && x === cursorX;
      let ch = cell.ch || " ";
      const st = styleOf(cell, isCur);
      if (run && (st !== runStyle || isCur !== runCursor)) flush();
      runStyle = st || null;
      runCursor = isCur;
      run += ch;
    }
    flush();
    return html;
  }

  function renderRowPlain(row: Row): string {
    return renderRow(row, -1, false);
  }

  function schedulePaint() {
    if (scheduled || destroyed) return;
    scheduled = true;
    requestAnimationFrame(paint);
  }

  function paint() {
    scheduled = false;
    if (destroyed) return;
    const curX = Math.min(active.cx, cols - 1);
    const curKey = cursorVisible
      ? `${active.cy},${curX},${altActive ? "a" : "m"}`
      : "hidden";
    if (curKey !== lastCursorKey) {
      const old = lastCursorKey.split(",");
      if (old.length >= 2) {
        const oy = parseInt(old[0], 10);
        if (!Number.isNaN(oy)) markRow(oy);
      }
      markRow(active.cy);
      lastCursorKey = curKey;
    }
    for (let y = 0; y < rows; y++) {
      const row = active.rows[y];
      if (!row.dirty) continue;
      const showCursor = cursorVisible && y === active.cy;
      const html = renderRow(row, showCursor ? curX : -1, showCursor);
      const el = rowEls[y];
      if (el) el.innerHTML = html;
      row.dirty = false;
    }
    if (followBottom) screen.scrollTop = screen.scrollHeight;
  }

  /* --- scrollback / scrolling -------------------------------------------- */

  function trimHistory() {
    while (historyEl.childElementCount > HISTORY_MAX)
      historyEl.removeChild(historyEl.firstElementChild!);
  }

  function pushHistoryRow(row: Row): HTMLDivElement | null {
    if (altActive) return null;
    const el = document.createElement("div");
    el.className = "pty-line";
    el.innerHTML = renderRowPlain(row);
    historyEl.appendChild(el);
    trimHistory();
    return el;
  }

  function scrollUpFull() {
    const topRow = active.rows.shift()!;
    const oldEl = rowEls.shift();
    if (oldEl) {
      if (!altActive) {
        oldEl.className = "pty-line";
        oldEl.innerHTML = renderRowPlain(topRow);
        historyEl.appendChild(oldEl);
        trimHistory();
      } else {
        oldEl.remove();
      }
    } else if (!altActive) {
      pushHistoryRow(topRow);
    }
    const fresh = blankRow();
    active.rows.push(fresh);
    const freshEl = document.createElement("div");
    freshEl.className = "pty-line";
    freshEl.innerHTML = renderRowPlain(fresh);
    fresh.dirty = false;
    activeEl.appendChild(freshEl);
    rowEls.push(freshEl);
  }

  function scrollRegionUp(top: number, bottom: number, count = 1) {
    for (let k = 0; k < count; k++) {
      if (top === 0 && bottom === rows - 1) {
        scrollUpFull();
        continue;
      }
      const removed = active.rows.splice(top, 1)[0];
      active.rows.splice(bottom, 0, removed);
      for (let x = 0; x < cols; x++) removed.cells[x] = blankCell();
      removed.dirty = true;
      for (let y = top; y <= bottom; y++) markRow(y);
    }
  }

  function scrollRegionDown(top: number, bottom: number, count = 1) {
    for (let k = 0; k < count; k++) {
      const removed = active.rows.splice(bottom, 1)[0];
      active.rows.splice(top, 0, removed);
      for (let x = 0; x < cols; x++) removed.cells[x] = blankCell();
      removed.dirty = true;
      for (let y = top; y <= bottom; y++) markRow(y);
    }
  }

  function lineFeed() {
    active.wrapPending = false;
    if (active.cy === active.scrollBottom) {
      scrollRegionUp(active.scrollTop, active.scrollBottom);
      active.cy = active.scrollBottom;
    } else if (active.cy < rows - 1) {
      active.cy++;
    }
  }

  function reverseIndex() {
    active.wrapPending = false;
    if (active.cy === active.scrollTop) {
      scrollRegionDown(active.scrollTop, active.scrollBottom);
      active.cy = active.scrollTop;
    } else if (active.cy > 0) {
      active.cy--;
    }
  }

  /* --- writing ------------------------------------------------------------ */

  function clearWideAt(row: Row, x: number) {
    const cell = row.cells[x];
    if (cell.wideTail) {
      if (x > 0) {
        row.cells[x - 1].ch = " ";
        row.cells[x - 1].wideTail = false;
      }
      cell.wideTail = false;
      cell.ch = " ";
    } else if (x + 1 < cols && row.cells[x + 1]?.wideTail) {
      row.cells[x + 1].wideTail = false;
      row.cells[x + 1].ch = " ";
    }
  }

  function putChar(ch: string, cp: number) {
    clampCursor();
    if (active.wrapPending && autoWrap) {
      active.wrapPending = false;
      active.cx = 0;
      lineFeed();
    }
    const w = cellWidth(cp);
    const row = active.rows[active.cy];
    if (w === 0) {
      /* Combining mark: attach to the previous cell if there is one. */
      let x = active.cx - 1;
      if (active.wrapPending) x = cols - 1;
      if (x >= 0) {
        while (x > 0 && row.cells[x].wideTail) x--;
        row.cells[x].ch += ch;
        markRow(active.cy);
      }
      return;
    }
    if (w === 2 && active.cx >= cols - 1 && autoWrap && cols > 1) {
      clearWideAt(row, cols - 1);
      active.cx = 0;
      active.wrapPending = false;
      lineFeed();
    }
    const r = active.rows[active.cy];
    const x = Math.min(active.cx, cols - 1);
    clearWideAt(r, x);
    if (w === 2 && x + 1 < cols) clearWideAt(r, x + 1);
    r.cells[x] = {
      ch,
      fg,
      bg,
      bold,
      dim,
      underline,
      inverse,
      wideTail: false,
    };
    if (w === 2 && x + 1 < cols) {
      r.cells[x + 1] = {
        ch: " ",
        fg,
        bg,
        bold,
        dim,
        underline,
        inverse,
        wideTail: true,
      };
    }
    markRow(active.cy);
    active.cx = x + w;
    if (active.cx >= cols) {
      if (autoWrap) {
        active.cx = cols;
        active.wrapPending = true;
      } else {
        active.cx = cols - 1;
      }
    }
  }

  function putSpace() {
    putChar(" ", 32);
  }

  function eraseCells(row: Row, from: number, to: number) {
    const a = Math.max(0, from);
    const b = Math.min(cols - 1, to);
    for (let x = a; x <= b; x++) {
      if (row.cells[x].wideTail && x > 0 && x - 1 >= a) {
        row.cells[x - 1].ch = " ";
        row.cells[x - 1].wideTail = false;
      }
      row.cells[x] = blankCell();
      if (x + 1 <= b) {
        /* handled as loop reaches the tail */
      }
    }
  }

  function clearScreenAll() {
    for (const r of active.rows) {
      for (let x = 0; x < cols; x++) r.cells[x] = blankCell();
      r.dirty = true;
    }
  }

  function resetFull() {
    mode = "ground";
    csiBuf = "";
    resetAttrs();
    cursorVisible = true;
    autoWrap = true;
    appCursor = false;
    altActive = false;
    altState = null;
    active = mainState;
    historyEl.innerHTML = "";
    historyEl.style.display = "";
    active.rows = Array.from({ length: rows }, () => blankRow());
    active.cx = 0;
    active.cy = 0;
    active.savedCx = 0;
    active.savedCy = 0;
    active.scrollTop = 0;
    active.scrollBottom = rows - 1;
    active.wrapPending = false;
    lastCursorKey = "";
    buildActiveDom();
  }

  /* --- CSI / SGR ---------------------------------------------------------- */

  function parseNums(body: string): number[] {
    if (!body) return [];
    const parts = body.split(";");
    return parts.map((p) => {
      const v = parseInt(p, 10);
      return Number.isNaN(v) ? 0 : v;
    });
  }

  function parseSgrParams(body: string): number[] {
    if (!body) return [0];
    const out: number[] = [];
    for (const item of body.split(";")) {
      if (item === "") {
        out.push(0);
        continue;
      }
      if (item.includes(":")) {
        const sub = item.split(":").map((x) => {
          const v = parseInt(x, 10);
          return Number.isNaN(v) ? 0 : v;
        });
        const head = sub[0];
        if ((head === 38 || head === 48) && sub.length >= 3) {
          if (sub[1] === 5) {
            out.push(head, 5, sub[2]);
          } else if (sub[1] === 2) {
            if (sub.length >= 6)
              out.push(head, 2, sub[sub.length - 3], sub[sub.length - 2], sub[sub.length - 1]);
            else if (sub.length >= 5)
              out.push(head, 2, sub[2], sub[3], sub[4]);
          } else {
            out.push(...sub);
          }
        } else if (head === 4 && sub[1] === 0) {
          out.push(24);
        } else {
          out.push(head);
        }
        continue;
      }
      const v = parseInt(item, 10);
      out.push(Number.isNaN(v) ? 0 : v);
    }
    return out;
  }

  function applySgr(body: string) {
    const p = parseSgrParams(body);
    for (let i = 0; i < p.length; i++) {
      const v = p[i];
      if (v === 0) resetAttrs();
      else if (v === 1) bold = true;
      else if (v === 2) dim = true;
      else if (v === 3) {
        /* italic unsupported */
      } else if (v === 4) underline = true;
      else if (v === 7) inverse = true;
      else if (v === 21) bold = true;
      else if (v === 22) {
        bold = false;
        dim = false;
      } else if (v === 23) {
        /* italic off */
      } else if (v === 24) underline = false;
      else if (v === 27) inverse = false;
      else if (v >= 30 && v <= 37) fg = BASE16[v - 30];
      else if (v === 38 || v === 48) {
        let color: string | null = null;
        if (p[i + 1] === 5 && i + 2 < p.length) {
          color = xterm256(p[i + 2]);
          i += 2;
        } else if (p[i + 1] === 2 && i + 4 < p.length) {
          color = rgb(p[i + 2], p[i + 3], p[i + 4]);
          i += 4;
        }
        if (color) {
          if (v === 38) fg = color;
          else bg = color;
        }
      } else if (v === 39) fg = null;
      else if (v >= 40 && v <= 47) bg = BASE16[v - 40];
      else if (v === 49) bg = null;
      else if (v >= 90 && v <= 97) fg = BASE16[v - 90 + 8];
      else if (v >= 100 && v <= 107) bg = BASE16[v - 100 + 8];
    }
  }

  function saveCursor() {
    active.savedCx = active.cx;
    active.savedCy = active.cy;
  }

  function restoreCursor() {
    active.cx = active.savedCx;
    active.cy = active.savedCy;
    active.wrapPending = false;
    clampCursor();
  }

  function setAlt(on: boolean) {
    if (on === altActive) return;
    if (on) {
      altState = makeScreen();
      active = altState;
      altActive = true;
      historyEl.style.display = "none";
      buildActiveDom();
    } else {
      active = mainState;
      altState = null;
      altActive = false;
      historyEl.style.display = "";
      fitRows(active);
      buildActiveDom();
    }
  }

  function handleModes(priv: string, body: string, on: boolean) {
    const nums = parseNums(body);
    for (const n of nums) {
      if (priv === "?") {
        if (n === 25) {
          cursorVisible = on;
          markRow(active.cy);
          lastCursorKey = "";
          schedulePaint();
        } else if (n === 7) autoWrap = on;
        else if (n === 1) appCursor = on;
        else if (n === 47 || n === 1047 || n === 1049) setAlt(on);
      }
      /* ANSI modes (4 insert, 20 newline) are ignored. */
    }
  }

  function handleCsi(raw: string, final: string) {
    let priv = "";
    let body = raw;
    if (body && "?>!<= ".includes(body[0])) {
      if (body[0] === ">" || body[0] === "!" || body[0] === "=" || body[0] === "<")
        priv = body[0];
      else priv = body[0];
      body = body.slice(1);
    }
    /* Drop intermediate bytes (space, !, $, etc.) for simple commands. */
    body = body.replace(/[ -/]+/g, "");
    if (priv === ">" || priv === "=" || priv === "<") {
      /* Secondary device attributes / queries: ignore. */
      if (final === "c") return;
    }
    const nums = parseNums(body);
    const n0 = nums[0] || 1;
    clampCursor();
    if (active.cx >= cols) {
      active.cx = cols - 1;
      active.wrapPending = false;
    }
    switch (final) {
      case "A":
        active.cy = Math.max(0, active.cy - n0);
        active.wrapPending = false;
        break;
      case "B":
        active.cy = Math.min(rows - 1, active.cy + n0);
        active.wrapPending = false;
        break;
      case "C":
        active.cx = Math.min(cols - 1, active.cx + n0);
        active.wrapPending = false;
        break;
      case "D":
        active.cx = Math.max(0, active.cx - n0);
        active.wrapPending = false;
        break;
      case "E":
        active.cy = Math.min(rows - 1, active.cy + n0);
        active.cx = 0;
        active.wrapPending = false;
        break;
      case "F":
        active.cy = Math.max(0, active.cy - n0);
        active.cx = 0;
        active.wrapPending = false;
        break;
      case "G":
      case "`":
        active.cx = Math.max(0, Math.min(cols - 1, n0 - 1));
        active.wrapPending = false;
        break;
      case "d":
        active.cy = Math.max(0, Math.min(rows - 1, n0 - 1));
        active.wrapPending = false;
        break;
      case "H":
      case "f": {
        const row = (nums[0] || 1) - 1;
        const col = (nums[1] || 1) - 1;
        active.cy = Math.max(0, Math.min(rows - 1, row));
        active.cx = Math.max(0, Math.min(cols - 1, col));
        active.wrapPending = false;
        break;
      }
      case "J": {
        const m = nums[0] || 0;
        if (m === 0) {
          eraseCells(active.rows[active.cy], active.cx, cols - 1);
          markRow(active.cy);
          for (let y = active.cy + 1; y < rows; y++) {
            for (let x = 0; x < cols; x++) active.rows[y].cells[x] = blankCell();
            markRow(y);
          }
        } else if (m === 1) {
          for (let y = 0; y < active.cy; y++) {
            for (let x = 0; x < cols; x++) active.rows[y].cells[x] = blankCell();
            markRow(y);
          }
          eraseCells(active.rows[active.cy], 0, active.cx);
          markRow(active.cy);
        } else {
          clearScreenAll();
          if (m === 3) historyEl.innerHTML = "";
        }
        break;
      }
      case "K": {
        const m = nums[0] || 0;
        if (m === 0) eraseCells(active.rows[active.cy], active.cx, cols - 1);
        else if (m === 1) eraseCells(active.rows[active.cy], 0, active.cx);
        else eraseCells(active.rows[active.cy], 0, cols - 1);
        markRow(active.cy);
        break;
      }
      case "L": {
        if (active.cy < active.scrollTop || active.cy > active.scrollBottom) break;
        for (let k = 0; k < n0; k++) {
          const removed = active.rows.splice(active.scrollBottom, 1)[0];
          active.rows.splice(active.cy, 0, removed);
          for (let x = 0; x < cols; x++) removed.cells[x] = blankCell();
          removed.dirty = true;
        }
        for (let y = active.cy; y <= active.scrollBottom; y++) markRow(y);
        break;
      }
      case "M": {
        if (active.cy < active.scrollTop || active.cy > active.scrollBottom) break;
        for (let k = 0; k < n0; k++) {
          const removed = active.rows.splice(active.cy, 1)[0];
          active.rows.splice(active.scrollBottom, 0, removed);
          for (let x = 0; x < cols; x++) removed.cells[x] = blankCell();
          removed.dirty = true;
        }
        for (let y = active.cy; y <= active.scrollBottom; y++) markRow(y);
        break;
      }
      case "P": {
        const row = active.rows[active.cy];
        const cnt = Math.min(n0, cols - active.cx);
        row.cells.splice(active.cx, cnt);
        while (row.cells.length < cols) row.cells.push(blankCell());
        if (row.cells.length > cols) row.cells.length = cols;
        markRow(active.cy);
        break;
      }
      case "@": {
        const row = active.rows[active.cy];
        const cnt = Math.min(n0, cols - active.cx);
        for (let k = 0; k < cnt; k++) row.cells.splice(active.cx, 0, blankCell());
        row.cells.length = cols;
        markRow(active.cy);
        break;
      }
      case "X": {
        const row = active.rows[active.cy];
        for (let k = 0; k < n0 && active.cx + k < cols; k++)
          row.cells[active.cx + k] = blankCell();
        markRow(active.cy);
        break;
      }
      case "S":
        scrollRegionUp(active.scrollTop, active.scrollBottom, n0);
        break;
      case "T":
        scrollRegionDown(active.scrollTop, active.scrollBottom, n0);
        break;
      case "r": {
        const top = (nums[0] || 1) - 1;
        const bottom = (nums[1] || rows) - 1;
        if (top >= 0 && top < bottom && bottom < rows) {
          active.scrollTop = top;
          active.scrollBottom = bottom;
        } else {
          active.scrollTop = 0;
          active.scrollBottom = rows - 1;
        }
        active.cx = 0;
        active.cy = active.scrollTop;
        active.wrapPending = false;
        break;
      }
      case "s":
        saveCursor();
        break;
      case "u":
        restoreCursor();
        break;
      case "m":
        applySgr(body);
        break;
      case "h":
        handleModes(priv, body, true);
        break;
      case "l":
        handleModes(priv, body, false);
        break;
      case "b": {
        /* REP: repeat the last written character. */
        const row = active.rows[active.cy];
        let x = Math.min(cols - 1, active.cx - 1);
        if (x >= 0) {
          const last = row.cells[x];
          for (let k = 0; k < n0; k++) putChar(last.ch || " ", (last.ch || " ").codePointAt(0) || 32);
        }
        break;
      }
      case "I": {
        active.cx = Math.min(cols - 1, (Math.floor(active.cx / 8) + n0) * 8);
        active.wrapPending = false;
        break;
      }
      case "Z": {
        active.cx = Math.max(0, Math.floor(active.cx / 8) * 8 - (n0 - 1) * 8);
        active.wrapPending = false;
        break;
      }
      default:
        break;
    }
    clampCursor();
  }

  function handleEsc(final: string) {
    if (final === "[") {
      mode = "csi";
      csiBuf = "";
    } else if (final === "]") {
      mode = "osc";
    } else if (final === "(" || final === ")" || final === "*" || final === "+") {
      mode = "charset";
    } else if (final === "7") {
      saveCursor();
    } else if (final === "8") {
      restoreCursor();
    } else if (final === "D") {
      lineFeed();
    } else if (final === "E") {
      active.cx = 0;
      lineFeed();
    } else if (final === "M") {
      reverseIndex();
    } else if (final === "c") {
      resetFull();
    } else {
      /* ESC = / > keypad modes, ESC \ ST and anything else: ignore. */
      mode = "ground";
    }
  }

  function feed(text: string) {
    if (!text || destroyed) return;
    let changed = false;
    for (let i = 0; i < text.length; i++) {
      const cp = text.codePointAt(i)!;
      const ch = String.fromCodePoint(cp);
      if (cp > 0xffff) i++;
      if (mode === "ground") {
        if (cp === 0x1b) {
          mode = "esc";
          continue;
        }
        if (cp === 0x0d) {
          active.cx = 0;
          active.wrapPending = false;
          changed = true;
          continue;
        }
        if (cp === 0x0a || cp === 0x0b || cp === 0x0c) {
          lineFeed();
          changed = true;
          continue;
        }
        if (cp === 0x08) {
          if (active.cx > 0) active.cx--;
          active.wrapPending = false;
          changed = true;
          continue;
        }
        if (cp === 0x09) {
          const next = Math.min(cols - 1, (Math.floor(active.cx / 8) + 1) * 8);
          active.cx = next;
          active.wrapPending = false;
          changed = true;
          continue;
        }
        if (cp === 0x07 || cp === 0x00 || cp === 0x0e || cp === 0x0f) continue;
        if (cp < 0x20 || cp === 0x7f) continue;
        putChar(ch, cp);
        changed = true;
        continue;
      }
      if (mode === "esc") {
        handleEsc(ch);
        continue;
      }
      if (mode === "charset") {
        mode = "ground";
        continue;
      }
      if (mode === "csi") {
        if (cp < 0x20) continue;
        if (cp >= 0x40 && cp <= 0x7e) {
          const final = ch;
          const body = csiBuf;
          csiBuf = "";
          mode = "ground";
          handleCsi(body, final);
          changed = true;
        } else {
          csiBuf += ch;
          if (csiBuf.length > 4096) {
            csiBuf = "";
            mode = "ground";
          }
        }
        continue;
      }
      if (mode === "osc") {
        if (cp === 0x07) {
          mode = "ground";
        } else if (cp === 0x1b) {
          mode = "osc_esc";
        }
        continue;
      }
      if (mode === "osc_esc") {
        if (cp === 0x5c) {
          mode = "ground";
        } else if (cp === 0x1b) {
          mode = "osc_esc";
        } else {
          mode = "osc";
        }
        continue;
      }
    }
    if (changed) {
      clampCursor();
      schedulePaint();
    }
  }

  function resize(c: number, r: number) {
    cols = Math.max(20, Math.min(300, c | 0));
    rows = Math.max(8, Math.min(120, r | 0));
    if (mainState.rows.length !== rows) fitRows(mainState);
    else for (const row of mainState.rows) {
      while (row.cells.length < cols) row.cells.push(blankCell());
      if (row.cells.length > cols) row.cells.length = cols;
      row.dirty = true;
    }
    mainState.scrollTop = 0;
    mainState.scrollBottom = rows - 1;
    if (altState) {
      if (altState.rows.length !== rows) fitRows(altState);
      else for (const row of altState.rows) {
        while (row.cells.length < cols) row.cells.push(blankCell());
        if (row.cells.length > cols) row.cells.length = cols;
        row.dirty = true;
      }
      altState.scrollTop = 0;
      altState.scrollBottom = rows - 1;
    }
    active = altActive && altState ? altState : mainState;
    clampCursor();
    buildActiveDom();
  }

  function measure() {
    const cs = getComputedStyle(screen);
    const tmp = document.createElement("span");
    tmp.textContent = "M";
    tmp.style.cssText = `position:absolute;visibility:hidden;font:${cs.font};white-space:pre`;
    document.body.appendChild(tmp);
    const cw = tmp.offsetWidth || 8;
    const ch = tmp.offsetHeight || 16;
    tmp.remove();
    const c = Math.max(20, Math.floor((screen.clientWidth - 16) / cw));
    const r = Math.max(8, Math.floor((screen.clientHeight - 16) / ch));
    return { cols: c, rows: r };
  }

  screen.addEventListener("scroll", () => {
    const gap = screen.scrollHeight - screen.scrollTop - screen.clientHeight;
    followBottom = gap <= 24;
  });

  function reset() {
    resetFull();
  }

  function destroy() {
    destroyed = true;
    screen.remove();
  }

  buildActiveDom();

  return {
    el: screen,
    feed,
    resize,
    measure,
    focus: () => screen.focus(),
    reset,
    destroy,
    get cols() {
      return cols;
    },
    get rows() {
      return rows;
    },
    get appCursor() {
      return appCursor;
    },
  };
}

export function decodeB64(b64: string): string {
  if (!b64) return "";
  try {
    const bin = atob(b64);
    const bytes = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
    return new TextDecoder("utf-8", { fatal: false }).decode(bytes);
  } catch {
    return "";
  }
}

export function encodeB64Utf8(text: string): string {
  const bytes = new TextEncoder().encode(text);
  let bin = "";
  const chunk = 0x8000;
  for (let i = 0; i < bytes.length; i += chunk) {
    bin += String.fromCharCode(...bytes.subarray(i, i + chunk));
  }
  return btoa(bin);
}
