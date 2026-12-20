/** Lightweight VT for the WebView PTY panel (ported from web/term.js). */

const FG = [
  "#6e6a86",
  "#eb6f92",
  "#9ccfd8",
  "#f6c177",
  "#31748f",
  "#c4a7e7",
  "#ebbcba",
  "#e0def4",
  "#908caa",
  "#eb6f92",
  "#9ccfd8",
  "#f6c177",
  "#31748f",
  "#c4a7e7",
  "#ebbcba",
  "#fffaf3",
];

type Cell = { ch: string; fg: number | null; bg: number | null; bold: boolean };

export type TermHandle = {
  el: HTMLPreElement;
  feed: (text: string) => void;
  resize: (c: number, r: number) => void;
  measure: () => { cols: number; rows: number };
  focus: () => void;
  destroy: () => void;
  cols: number;
  rows: number;
};

export function createTerm(host: HTMLElement): TermHandle {
  const screen = document.createElement("pre");
  screen.className = "pty-screen";
  screen.setAttribute("role", "log");
  screen.setAttribute("aria-live", "polite");
  screen.tabIndex = 0;
  host.appendChild(screen);

  let cols = 80;
  let rows = 24;
  let cells: Cell[][] = [];
  let cx = 0;
  let cy = 0;
  let fg: number | null = null;
  let bg: number | null = null;
  let bold = false;
  let dirty = true;
  let esc: null | "esc" | "csi" = null;
  let csiBody = "";

  function blankRow(): Cell[] {
    const row = new Array(cols);
    for (let i = 0; i < cols; i++)
      row[i] = { ch: " ", fg: null, bg: null, bold: false };
    return row;
  }

  function ensure() {
    while (cells.length < rows) cells.push(blankRow());
    while (cells.length > rows) cells.pop();
    for (let y = 0; y < rows; y++) {
      while (cells[y].length < cols)
        cells[y].push({ ch: " ", fg: null, bg: null, bold: false });
      if (cells[y].length > cols) cells[y].length = cols;
    }
  }

  function clampCursor() {
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx >= cols) cx = cols - 1;
    if (cy >= rows) cy = rows - 1;
  }

  function scrollUp() {
    cells.shift();
    cells.push(blankRow());
  }

  function put(ch: string) {
    ensure();
    if (ch === "\n") {
      cx = 0;
      cy++;
      if (cy >= rows) {
        scrollUp();
        cy = rows - 1;
      }
      return;
    }
    if (ch === "\r") {
      cx = 0;
      return;
    }
    if (ch === "\b") {
      if (cx > 0) cx--;
      return;
    }
    if (ch === "\t") {
      const next = Math.min(cols - 1, (Math.floor(cx / 8) + 1) * 8);
      while (cx < next) put(" ");
      return;
    }
    if (ch < " " && ch !== "\n") return;
    clampCursor();
    cells[cy][cx] = { ch, fg, bg, bold };
    cx++;
    if (cx >= cols) {
      cx = 0;
      cy++;
      if (cy >= rows) {
        scrollUp();
        cy = rows - 1;
      }
    }
  }

  function clearScreen() {
    cells = [];
    ensure();
    cx = 0;
    cy = 0;
  }

  function eraseInDisplay(mode: number) {
    ensure();
    if (mode === 2 || mode === 3) {
      clearScreen();
      return;
    }
    if (mode === 0) {
      for (let x = cx; x < cols; x++)
        cells[cy][x] = { ch: " ", fg: null, bg: null, bold: false };
      for (let y = cy + 1; y < rows; y++) cells[y] = blankRow();
    } else if (mode === 1) {
      for (let y = 0; y < cy; y++) cells[y] = blankRow();
      for (let x = 0; x <= cx; x++)
        cells[cy][x] = { ch: " ", fg: null, bg: null, bold: false };
    }
  }

  function eraseInLine(mode: number) {
    ensure();
    clampCursor();
    if (mode === 2) cells[cy] = blankRow();
    else if (mode === 1) {
      for (let x = 0; x <= cx; x++)
        cells[cy][x] = { ch: " ", fg: null, bg: null, bold: false };
    } else {
      for (let x = cx; x < cols; x++)
        cells[cy][x] = { ch: " ", fg: null, bg: null, bold: false };
    }
  }

  function applySgr(params: number[]) {
    if (!params.length) params = [0];
    for (const p of params) {
      if (p === 0) {
        fg = bg = null;
        bold = false;
      } else if (p === 1) bold = true;
      else if (p === 22) bold = false;
      else if (p === 39) fg = null;
      else if (p === 49) bg = null;
      else if (p >= 30 && p <= 37) fg = p - 30;
      else if (p >= 90 && p <= 97) fg = p - 90 + 8;
      else if (p >= 40 && p <= 47) bg = p - 40;
      else if (p >= 100 && p <= 107) bg = p - 100 + 8;
    }
  }

  function handleCsi(body: string, final: string) {
    const parts = body ? body.split(";") : [];
    const nums = parts.map((p) => (p === "" ? 0 : parseInt(p, 10) || 0));
    ensure();
    clampCursor();
    if (final === "A") cy = Math.max(0, cy - (nums[0] || 1));
    else if (final === "B") cy = Math.min(rows - 1, cy + (nums[0] || 1));
    else if (final === "C") cx = Math.min(cols - 1, cx + (nums[0] || 1));
    else if (final === "D") cx = Math.max(0, cx - (nums[0] || 1));
    else if (final === "H" || final === "f") {
      cy = Math.max(0, Math.min(rows - 1, (nums[0] || 1) - 1));
      cx = Math.max(0, Math.min(cols - 1, (nums[1] || 1) - 1));
    } else if (final === "J") eraseInDisplay(nums[0] || 0);
    else if (final === "K") eraseInLine(nums[0] || 0);
    else if (final === "m") applySgr(nums);
    else if (final === "G")
      cx = Math.max(0, Math.min(cols - 1, (nums[0] || 1) - 1));
  }

  function escapeHtml(s: string) {
    return s.replace(
      /[&<>"']/g,
      (c) =>
        ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[
          c
        ]!,
    );
  }

  function styleOf(cell: Cell) {
    const parts: string[] = [];
    if (cell.bold) parts.push("font-weight:600");
    if (cell.fg != null) parts.push("color:" + FG[cell.fg & 15]);
    if (cell.bg != null) parts.push("background:" + FG[cell.bg & 15]);
    return parts.join(";");
  }

  function paint() {
    if (!dirty) return;
    dirty = false;
    ensure();
    let html = "";
    for (let y = 0; y < rows; y++) {
      let line = "";
      let open = "";
      const flush = (s: string) => {
        if (!s) return "";
        if (!open) return escapeHtml(s);
        return `<span style="${open}">${escapeHtml(s)}</span>`;
      };
      let run = "";
      let style = "";
      for (let x = 0; x < cols; x++) {
        const cell = cells[y][x];
        const st = styleOf(cell);
        if (st !== style) {
          line += flush(run);
          run = cell.ch;
          style = st;
          open = style;
        } else run += cell.ch;
      }
      line += flush(run);
      html += line.replace(/\s+$/, "") + "\n";
    }
    screen.innerHTML = html;
    screen.scrollTop = screen.scrollHeight;
  }

  function feed(text: string) {
    if (!text) return;
    for (let i = 0; i < text.length; i++) {
      const ch = text[i];
      if (esc === null) {
        if (ch === "\u001b") {
          esc = "esc";
          continue;
        }
        put(ch);
        continue;
      }
      if (esc === "esc") {
        if (ch === "[") {
          esc = "csi";
          csiBody = "";
          continue;
        }
        esc = null;
        continue;
      }
      if (esc === "csi") {
        if ((ch >= "0" && ch <= "9") || ch === ";" || ch === "?") {
          csiBody += ch;
          continue;
        }
        handleCsi(csiBody.replace(/^\?/, ""), ch);
        esc = null;
        csiBody = "";
      }
    }
    dirty = true;
    paint();
  }

  function resize(c: number, r: number) {
    cols = Math.max(20, Math.min(300, c | 0));
    rows = Math.max(8, Math.min(120, r | 0));
    ensure();
    clampCursor();
    dirty = true;
    paint();
  }

  function measure() {
    const cs = getComputedStyle(screen);
    const tmp = document.createElement("span");
    tmp.textContent = "M";
    tmp.style.cssText = `position:absolute;visibility:hidden;font:${cs.font}`;
    document.body.appendChild(tmp);
    const cw = tmp.offsetWidth || 8;
    const ch = tmp.offsetHeight || 16;
    tmp.remove();
    const c = Math.max(20, Math.floor((screen.clientWidth - 16) / cw));
    const r = Math.max(8, Math.floor((screen.clientHeight - 16) / ch));
    return { cols: c, rows: r };
  }

  clearScreen();
  paint();

  return {
    el: screen,
    feed,
    resize,
    measure,
    focus: () => screen.focus(),
    destroy: () => screen.remove(),
    get cols() {
      return cols;
    },
    get rows() {
      return rows;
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
