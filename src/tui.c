#define _GNU_SOURCE

#include "cst_agent.h"
#include "sashidown.h"

#include <locale.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>
#include <wctype.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

/* Curses: ncursesw on Unix, PDCurses (wide) on Windows. */
#if defined(CST_USE_PDCURSES) || defined(_WIN32)
#ifndef PDC_WIDE
#define PDC_WIDE 1
#endif
#ifndef NCURSES_MOUSE_VERSION
#define NCURSES_MOUSE_VERSION 2
#endif
#include <curses.h>
#ifndef BUTTON4_PRESSED
#define BUTTON4_PRESSED 0
#endif
#ifndef BUTTON5_PRESSED
#define BUTTON5_PRESSED 0
#endif
#ifndef KEY_RESIZE
#define KEY_RESIZE 0632
#endif
/* MinGW often lacks wcwidth; simple East-Asian / ASCII heuristic. */
static int cst_wcwidth(wchar_t wc) {
  if (wc == 0)
    return 0;
  if (wc < 32 || (wc >= 0x7f && wc < 0xa0))
    return -1;
  if (wc >= 0x1100 &&
      (wc <= 0x115f || wc == 0x2329 || wc == 0x232a ||
       (wc >= 0x2e80 && wc <= 0xa4cf && wc != 0x303f) ||
       (wc >= 0xac00 && wc <= 0xd7a3) || (wc >= 0xf900 && wc <= 0xfaff) ||
       (wc >= 0xfe10 && wc <= 0xfe19) || (wc >= 0xfe30 && wc <= 0xfe6f) ||
       (wc >= 0xff00 && wc <= 0xff60) || (wc >= 0xffe0 && wc <= 0xffe6) ||
       (wc >= 0x20000 && wc <= 0x2fffd) || (wc >= 0x30000 && wc <= 0x3fffd)))
    return 2;
  return 1;
}
#define wcwidth cst_wcwidth
#else
#include <ncurses.h>
#endif

#ifdef _WIN32
static void cst_usleep(unsigned usec) {
  Sleep((usec + 999) / 1000);
}
static int cst_clock_gettime_mono(struct timespec *ts) {
  static LARGE_INTEGER freq;
  static int init;
  LARGE_INTEGER c;
  if (!init) {
    QueryPerformanceFrequency(&freq);
    init = 1;
  }
  QueryPerformanceCounter(&c);
  ts->tv_sec = (time_t)(c.QuadPart / freq.QuadPart);
  ts->tv_nsec =
      (long)(((c.QuadPart % freq.QuadPart) * 1000000000ULL) / freq.QuadPart);
  return 0;
}
#define usleep(us) cst_usleep((unsigned)(us))
#define clock_gettime(clk, ts) cst_clock_gettime_mono(ts)
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
#endif

/*
 * OpenCode-inspired C ncurses/PDCurses TUI:
 * structured transcript blocks, thinking/tool cards, permissions, cancel.
 */

#define INPUT_CAP 4096
#define SCROLL_SPEED 3
#define REPLAY_MSGS 30
#define MD_INIT (64 * 1024)
#define ANSI_INIT (64 * 1024)
#define TOOL_PREVIEW_LINES 3
#define DIFF_FOLD_LINES 40
#define BLOCKS_INIT 64
#define MAX_RENDER_LINES 65536
#define PROMPT_HIST_CAP 50
#define QUEUE_CAP 3
#define INPUT_MAX_ROWS 6

/* Color pair indices */
enum {
  CP_HEADER = 1,
  CP_STATUS,
  CP_INPUT,
  CP_PRIMARY,   /* user / accents */
  CP_ASSIST,    /* cyan assistant */
  CP_MUTED,
  CP_SUCCESS,
  CP_ERROR,
  CP_TOOL,
  CP_PANEL,     /* transcript bg */
  CP_SGR_GREEN,
  CP_SGR_YELLOW,
  CP_SGR_CYAN,
  CP_SGR_MAGENTA,
  /* OpenCode-style structured diff (bg distinguishes add/del/context) */
  CP_DIFF_ADD,
  CP_DIFF_DEL,
  CP_DIFF_CTX
};

typedef enum {
  BLK_USER = 0,
  BLK_ASSISTANT,
  BLK_THINK,
  BLK_TOOL,
  BLK_STATUS,
  BLK_SYSTEM
} block_kind_t;

typedef struct {
  block_kind_t kind;
  char *title;
  char *body;      /* raw text / markdown / tool output */
  char *render;    /* ANSI for assistant; NULL → draw body */
  int expanded;
  char meta[256];  /* phase / timing / detail */
  char tool_name[CTL_MAX_NAME];
  char tool_id[CTL_MAX_ID];
} block_t;

typedef struct {
  block_t *items;
  int n;
  int cap;
} blocks_t;

typedef struct {
  cst_agent_t *agent;
  WINDOW *header;
  WINDOW *logw;
  WINDOW *status;
  WINDOW *input;
  int rows, cols;
  int input_rows; /* 1..INPUT_MAX_ROWS */

  blocks_t hist; /* sealed blocks */
  block_t live;  /* streaming assistant (kind set when as_live) */
  int as_live;
  char *md_live;
  size_t md_len;
  size_t md_cap;

  int log_scroll;
  char inbuf[INPUT_CAP];
  size_t in_len;
  char status_msg[512];

  int busy;
  int details_all; /* /details: expand all tool bodies */
  int awaiting_perm;
  int think_idx; /* hist index of open think, or -1 */
  int last_tool_idx;
  int focus_think_idx;
  struct timespec think_t0;
  int think_timing; /* think_t0 valid */

  /* Prompt history (newest at end). hist_browse=-1 means live buffer. */
  char *prompt_hist[PROMPT_HIST_CAP];
  int prompt_hist_n;
  int hist_browse;

  /* Busy-turn FIFO */
  char *queue[QUEUE_CAP];
  int queue_n;

  /* Session-scoped always-allow (process lifetime). */
  int always_shell;
  int always_write; /* write_file + apply_patch */

  /* Permission handshake (worker → main). */
  volatile int perm_ask;
  volatile int perm_ans; /* -1 waiting, 0 deny, 1 allow */
  char perm_tool[CTL_MAX_NAME];
  char perm_detail[512];

  pthread_mutex_t mu;
  volatile int dirty;
  volatile int turn_done;
  int turn_rc;
  char turn_err[512];
} tui_t;

/* --- UTF-8 helpers -------------------------------------------------------- */

static size_t utf8_prev_len(const char *s, size_t len) {
  if (len == 0)
    return 0;
  size_t i = len - 1;
  while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80)
    i--;
  return len - i;
}

static int utf8_decode(const char *s, size_t avail, wchar_t *wc, size_t *eaten) {
  if (avail == 0)
    return -1;
  mbstate_t st;
  memset(&st, 0, sizeof(st));
  size_t n = mbrtowc(wc, s, avail, &st);
  if (n == (size_t)-1 || n == (size_t)-2 || n == 0) {
    *wc = (unsigned char)s[0];
    *eaten = 1;
    return 0;
  }
  *eaten = n;
  return 0;
}

static int utf8_width(wchar_t wc) {
  int w = wcwidth(wc);
  if (w < 0)
    return 1;
  return w;
}

static int utf8_cols(const char *s, size_t n) {
  int cols = 0;
  size_t i = 0;
  while (i < n) {
    wchar_t wc;
    size_t eaten;
    utf8_decode(s + i, n - i, &wc, &eaten);
    cols += utf8_width(wc);
    i += eaten;
  }
  return cols;
}

static size_t utf8_fit_cols(const char *s, size_t n, int max_cols) {
  int cols = 0;
  size_t i = 0;
  while (i < n) {
    wchar_t wc;
    size_t eaten;
    utf8_decode(s + i, n - i, &wc, &eaten);
    int w = utf8_width(wc);
    if (cols + w > max_cols)
      break;
    cols += w;
    i += eaten;
  }
  return i;
}

static const char *utf8_tail_cols(const char *s, size_t n, int max_cols,
                                  size_t *out_len) {
  if (utf8_cols(s, n) <= max_cols) {
    *out_len = n;
    return s;
  }
  size_t i = 0;
  while (i < n) {
    wchar_t wc;
    size_t eaten;
    utf8_decode(s + i, n - i, &wc, &eaten);
    i += eaten;
    if (utf8_cols(s + i, n - i) <= max_cols) {
      *out_len = n - i;
      return s + i;
    }
  }
  *out_len = 0;
  return s + n;
}

static size_t ansi_skip(const char *s, size_t n) {
  if (n < 2 || (unsigned char)s[0] != 0x1b)
    return 0;
  if (s[1] == '[') {
    size_t i = 2;
    while (i < n) {
      unsigned char c = (unsigned char)s[i++];
      if (c >= 0x40 && c <= 0x7e)
        return i;
    }
    return 0;
  }
  return 2;
}

static char *xstrdup(const char *s) {
  if (!s)
    s = "";
  size_t n = strlen(s);
  char *p = malloc(n + 1);
  if (!p)
    return NULL;
  memcpy(p, s, n + 1);
  return p;
}

static char *xstrndup(const char *s, size_t n) {
  char *p = malloc(n + 1);
  if (!p)
    return NULL;
  memcpy(p, s, n);
  p[n] = 0;
  return p;
}

/* --- theme ---------------------------------------------------------------- */

/* OpenCode dark panel — never inherit terminal default bg. */
static void theme_init(void) {
  if (!has_colors())
    return;
  start_color();
  /* Do NOT call use_default_colors(): -1 would leak the terminal theme. */

  short primary = COLOR_YELLOW;
  short panel = COLOR_BLACK;
  short muted = COLOR_CYAN;
  short success = COLOR_GREEN;
  short err = COLOR_RED;
  short assist = COLOR_CYAN;
  short text = COLOR_WHITE;

  if (COLORS >= 256) {
    /* Prefer xterm-256 slots so we don't bleach the 8 ANSI base colors.
     * panel #121212→233, primary #fab283→216, muted #808080→244 */
    primary = 216;
    panel = 233;   /* #121212 — darker than 234 to avoid washed look */
    muted = 244;
    success = 114;
    err = 167;
    assist = 74;   /* soft cyan, not neon */
    text = 250;    /* #bcbcbc — not near-white */
    if (can_change_color()) {
      /* Tune those slots toward exact OpenCode hex */
      init_color(216, 980, 698, 514); /* #fab283 */
      init_color(233, 70, 70, 70);    /* #121212 */
      init_color(244, 502, 502, 502); /* #808080 */
      init_color(250, 720, 720, 720); /* body text */
      init_color(114, 400, 750, 450);
      init_color(167, 850, 320, 320);
      init_color(74, 350, 700, 750);
    }
  } else if (can_change_color() && COLORS >= 8) {
    init_color(COLOR_BLACK, 70, 70, 70);    /* panel #121212 */
    init_color(COLOR_YELLOW, 980, 698, 514); /* primary */
    init_color(COLOR_CYAN, 502, 502, 502);  /* muted (reuse cyan slot) */
    init_color(COLOR_WHITE, 720, 720, 720); /* body text */
    init_color(COLOR_GREEN, 400, 750, 450);
    init_color(COLOR_RED, 850, 320, 320);
    init_color(COLOR_BLUE, 350, 700, 750); /* assist */
    panel = COLOR_BLACK;
    primary = COLOR_YELLOW;
    muted = COLOR_CYAN;
    text = COLOR_WHITE;
    success = COLOR_GREEN;
    err = COLOR_RED;
    assist = COLOR_BLUE;
  }

  /* Header is dark too — primary only as text accent (not a bright bar). */
  init_pair(CP_HEADER, primary, panel);
  init_pair(CP_STATUS, muted, panel);
  init_pair(CP_INPUT, text, panel);
  init_pair(CP_PRIMARY, primary, panel);
  init_pair(CP_ASSIST, assist, panel);
  init_pair(CP_MUTED, muted, panel);
  init_pair(CP_SUCCESS, success, panel);
  init_pair(CP_ERROR, err, panel);
  init_pair(CP_TOOL, primary, panel);
  init_pair(CP_PANEL, text, panel);
  init_pair(CP_SGR_GREEN, success, panel);
  init_pair(CP_SGR_YELLOW, primary, panel);
  init_pair(CP_SGR_CYAN, assist, panel);
  if (COLORS >= 256)
    init_pair(CP_SGR_MAGENTA, 176, panel);
  else
    init_pair(CP_SGR_MAGENTA, COLOR_MAGENTA, panel);

  /* Diff rows: high-contrast xterm-256 palette only.
   * Do NOT init_color() cube indices 16–21 — many terminals ignore it and leave
   * default blues, which made add/del rows unreadable (dark-on-blue). */
  if (COLORS >= 256) {
    init_pair(CP_DIFF_ADD, 157, 22);  /* #afff87 on #005f00 */
    init_pair(CP_DIFF_DEL, 203, 52);  /* #ff5f5f on #5f0000 */
    init_pair(CP_DIFF_CTX, 252, panel); /* bright gray on panel */
  } else {
    init_pair(CP_DIFF_ADD, COLOR_GREEN, COLOR_BLACK);
    init_pair(CP_DIFF_DEL, COLOR_RED, COLOR_BLACK);
    init_pair(CP_DIFF_CTX, COLOR_WHITE, COLOR_BLACK);
  }
}

static void theme_paint_root(void) {
  if (!has_colors())
    return;
  wbkgd(stdscr, COLOR_PAIR(CP_PANEL));
  werase(stdscr);
  wnoutrefresh(stdscr);
}

/* --- blocks --------------------------------------------------------------- */

static void block_clear(block_t *b) {
  if (!b)
    return;
  free(b->title);
  free(b->body);
  free(b->render);
  memset(b, 0, sizeof(*b));
}

static void blocks_init(blocks_t *bs) {
  bs->items = calloc((size_t)BLOCKS_INIT, sizeof(block_t));
  bs->n = 0;
  bs->cap = bs->items ? BLOCKS_INIT : 0;
}

static void blocks_free(blocks_t *bs) {
  if (!bs)
    return;
  for (int i = 0; i < bs->n; i++)
    block_clear(&bs->items[i]);
  free(bs->items);
  bs->items = NULL;
  bs->n = bs->cap = 0;
}

static void blocks_clear(blocks_t *bs) {
  for (int i = 0; i < bs->n; i++)
    block_clear(&bs->items[i]);
  bs->n = 0;
}

static block_t *blocks_push(blocks_t *bs) {
  if (!bs->items)
    return NULL;
  if (bs->n >= bs->cap) {
    int nc = bs->cap * 2;
    block_t *ni = realloc(bs->items, (size_t)nc * sizeof(block_t));
    if (!ni)
      return NULL;
    memset(ni + bs->cap, 0, (size_t)(nc - bs->cap) * sizeof(block_t));
    bs->items = ni;
    bs->cap = nc;
  }
  block_t *b = &bs->items[bs->n++];
  memset(b, 0, sizeof(*b));
  return b;
}

static void block_set_title(block_t *b, const char *t) {
  free(b->title);
  b->title = xstrdup(t ? t : "");
}

static void block_set_body(block_t *b, const char *s, size_t n) {
  free(b->body);
  b->body = n ? xstrndup(s, n) : xstrdup("");
}

static void block_append_body(block_t *b, const char *s, size_t n) {
  if (!s || !n)
    return;
  size_t old = b->body ? strlen(b->body) : 0;
  char *nb = realloc(b->body, old + n + 1);
  if (!nb)
    return;
  memcpy(nb + old, s, n);
  nb[old + n] = 0;
  b->body = nb;
}

/* Markdown → ANSI via Sashidown. */
static int md_to_ansi_dyn(const char *md, size_t md_len, char **outp,
                          size_t *out_len) {
  if (!md || !outp)
    return -1;
  if (md_len == 0) {
    *outp = NULL;
    if (out_len)
      *out_len = 0;
    return 0;
  }
  size_t cap = ANSI_INIT;
  char *out = malloc(cap);
  if (!out)
    return -1;
  for (;;) {
    size_t n = 0;
    int rc = sashidown_convert(md, md_len, out, cap, &n, SASHIDOWN_FMT_ANSI);
    if (rc == 0) {
      *outp = out;
      if (out_len)
        *out_len = n;
      return 0;
    }
    size_t nc = cap * 2;
    if (nc < md_len * 4)
      nc = md_len * 4;
    if (nc > 16 * 1024 * 1024) {
      free(out);
      out = malloc(md_len + 1);
      if (!out)
        return -1;
      memcpy(out, md, md_len);
      out[md_len] = 0;
      *outp = out;
      if (out_len)
        *out_len = md_len;
      return 0;
    }
    char *nb = realloc(out, nc);
    if (!nb) {
      free(out);
      return -1;
    }
    out = nb;
    cap = nc;
  }
}

static void block_render_assistant(block_t *b) {
  free(b->render);
  b->render = NULL;
  if (!b->body || !b->body[0])
    return;
  char *ansi = NULL;
  size_t n = 0;
  if (md_to_ansi_dyn(b->body, strlen(b->body), &ansi, &n) == 0 && ansi) {
    b->render = ansi;
  }
}

static const char *tool_prefix(const char *name) {
  if (!name)
    return "•";
  if (strcmp(name, "run_shell") == 0)
    return "$";
  if (strcmp(name, "write_file") == 0 || strcmp(name, "apply_patch") == 0)
    return "←";
  if (strcmp(name, "read_file") == 0)
    return "✱";
  return "•";
}

static void tool_arg_summary(const ctl_tool_call_t *call, char *out,
                             size_t out_sz) {
  out[0] = 0;
  if (!call || out_sz == 0)
    return;
  const char *prefer = NULL;
  if (strcmp(call->name, "run_shell") == 0)
    prefer = "cmd";
  else if (strcmp(call->name, "read_file") == 0 ||
           strcmp(call->name, "write_file") == 0)
    prefer = "path";
  else if (strcmp(call->name, "apply_patch") == 0)
    prefer = "patch";

  for (int i = 0; i < call->nargs; i++) {
    if (prefer && strcmp(call->args[i].key, prefer) != 0)
      continue;
    const char *v = call->args[i].value ? call->args[i].value : "";
    size_t len = call->args[i].value_len;
    if (len == 0 && v[0])
      len = strlen(v);
    if (len > 80)
      len = 80;
    snprintf(out, out_sz, "%.*s%s", (int)len, v, len >= 80 ? "…" : "");
    return;
  }
  if (call->nargs > 0 && call->args[0].value) {
    size_t len = call->args[0].value_len;
    if (len == 0)
      len = strlen(call->args[0].value);
    if (len > 80)
      len = 80;
    snprintf(out, out_sz, "%.*s%s", (int)len, call->args[0].value,
             len >= 80 ? "…" : "");
  }
}

static void tui_lock(tui_t *t) { pthread_mutex_lock(&t->mu); }
static void tui_unlock(tui_t *t) { pthread_mutex_unlock(&t->mu); }
static void tui_mark_dirty(tui_t *t) { t->dirty = 1; }

static void set_status_locked(tui_t *t, const char *msg) {
  snprintf(t->status_msg, sizeof(t->status_msg), "%s", msg ? msg : "");
  tui_mark_dirty(t);
}

static void set_status(tui_t *t, const char *msg) {
  tui_lock(t);
  set_status_locked(t, msg);
  tui_unlock(t);
}

static void short_session_id(tui_t *t, char *out, size_t out_sz) {
  out[0] = 0;
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  if (!cfg)
    return;
  char id[128] = {0};
  if (cst_agent_store_get_current(cfg->workspace_root, id, sizeof(id)) == 0 &&
      id[0])
    snprintf(out, out_sz, "%.8s", id);
}

static void status_idle(tui_t *t) {
  char sid[16] = {0};
  short_session_id(t, sid, sizeof(sid));
  if (t->queue_n > 0) {
    snprintf(t->status_msg, sizeof(t->status_msg),
             "ready · queued %d · empty Enter = next · /help%s%s", t->queue_n,
             sid[0] ? " · " : "", sid[0] ? sid : "");
  } else if (sid[0]) {
    snprintf(t->status_msg, sizeof(t->status_msg),
             "ready · Esc cancel · Ctrl+N newline · /help · session %s", sid);
  } else {
    snprintf(t->status_msg, sizeof(t->status_msg),
             "ready · Esc cancel · Ctrl+N newline · /help");
  }
}

/* --- live assistant ------------------------------------------------------- */

static void live_end_cleanup(tui_t *t) {
  block_clear(&t->live);
  free(t->md_live);
  t->md_live = NULL;
  t->md_len = 0;
  t->md_cap = 0;
  t->as_live = 0;
}

static void live_begin(tui_t *t) {
  live_end_cleanup(t);
  t->md_cap = MD_INIT;
  t->md_live = calloc(1, t->md_cap);
  t->md_len = 0;
  t->live.kind = BLK_ASSISTANT;
  block_set_title(&t->live, "Assistant");
  t->live.expanded = 1;
  t->as_live = 1;
}

static void live_feed(tui_t *t, const char *text, size_t len) {
  if (!t->as_live || !text || !len)
    return;
  if (t->md_len + len + 1 > t->md_cap) {
    size_t nc = t->md_cap * 2;
    while (nc < t->md_len + len + 1)
      nc *= 2;
    char *nb = realloc(t->md_live, nc);
    if (!nb)
      return;
    t->md_live = nb;
    t->md_cap = nc;
  }
  memcpy(t->md_live + t->md_len, text, len);
  t->md_len += len;
  t->md_live[t->md_len] = 0;
  /* During stream show raw markdown; convert on seal. */
  free(t->live.body);
  t->live.body = xstrndup(t->md_live, t->md_len);
  free(t->live.render);
  t->live.render = NULL;
}

static void live_seal(tui_t *t) {
  if (!t->as_live)
    return;
  block_t *b = blocks_push(&t->hist);
  if (b) {
    b->kind = BLK_ASSISTANT;
    block_set_title(b, "Assistant");
    if (t->md_len)
      block_set_body(b, t->md_live, t->md_len);
    else if (t->live.body)
      block_set_body(b, t->live.body, strlen(t->live.body));
    b->expanded = 1;
    block_render_assistant(b);
  }
  live_end_cleanup(t);
}

static void collapse_open_think(tui_t *t) {
  if (t->think_idx < 0 || t->think_idx >= t->hist.n)
    return;
  block_t *th = &t->hist.items[t->think_idx];
  if (th->kind != BLK_THINK)
    return;
  th->expanded = 0;
  char title[64];
  if (t->think_timing) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double sec = (double)(now.tv_sec - t->think_t0.tv_sec) +
                 (double)(now.tv_nsec - t->think_t0.tv_nsec) / 1e9;
    if (sec < 0)
      sec = 0;
    if (sec < 1.0)
      snprintf(title, sizeof(title), "Thought · %.1fs", sec);
    else
      snprintf(title, sizeof(title), "Thought · %.1fs", sec);
    t->think_timing = 0;
  } else {
    snprintf(title, sizeof(title), "Thought");
  }
  block_set_title(th, title);
  t->think_idx = -1;
}

static int find_tool_block(tui_t *t, const char *id) {
  if (!id || !id[0])
    return -1;
  for (int i = t->hist.n - 1; i >= 0; i--) {
    block_t *b = &t->hist.items[i];
    if (b->kind == BLK_TOOL && strcmp(b->tool_id, id) == 0)
      return i;
  }
  return -1;
}

static void attach_tool_output_from_session(tui_t *t, block_t *b) {
  if (!b || b->kind != BLK_TOOL || !b->tool_id[0])
    return;
  cst_session_t *s = cst_agent_session(t->agent);
  if (!s)
    return;
  int n = cst_session_count(s);
  for (int i = n - 1; i >= 0; i--) {
    const cst_message_t *m = cst_session_get(s, i);
    if (!m || m->role != CST_ROLE_TOOL)
      continue;
    if (strcmp(m->tool_call_id, b->tool_id) != 0)
      continue;
    if (m->content)
      block_set_body(b, m->content, strlen(m->content));
    return;
  }
}

/* --- drawing: SGR --------------------------------------------------------- */

typedef struct {
  int attrs;
  int pair;
} sty_t;

static void sgr_apply(sty_t *st, int code) {
  switch (code) {
  case 0:
    st->attrs = 0;
    st->pair = 0;
    break;
  case 1:
    st->attrs |= A_BOLD;
    break;
  case 2:
    st->attrs |= A_DIM;
    break;
  case 3:
#ifdef A_ITALIC
    st->attrs |= A_ITALIC;
#endif
    break;
  case 4:
    st->attrs |= A_UNDERLINE;
    break;
  case 7:
    st->attrs |= A_REVERSE;
    break;
  case 22:
    st->attrs &= ~(A_BOLD | A_DIM);
    break;
  case 23:
#ifdef A_ITALIC
    st->attrs &= ~A_ITALIC;
#endif
    break;
  case 24:
    st->attrs &= ~A_UNDERLINE;
    break;
  case 27:
    st->attrs &= ~A_REVERSE;
    break;
  case 32:
  case 92:
    st->pair = CP_SGR_GREEN;
    break;
  case 33:
  case 93:
    st->pair = CP_SGR_YELLOW;
    break;
  case 36:
  case 96:
    st->pair = CP_SGR_CYAN;
    break;
  case 35:
  case 95:
    st->pair = CP_SGR_MAGENTA;
    break;
  case 39:
    st->pair = 0;
    break;
  default:
    break;
  }
}

static size_t sgr_parse(const char *s, size_t n, sty_t *st) {
  if (n < 3 || (unsigned char)s[0] != 0x1b || s[1] != '[')
    return 0;
  size_t i = 2;
  int val = 0, have = 0;
  while (i < n) {
    unsigned char c = (unsigned char)s[i++];
    if (c >= '0' && c <= '9') {
      val = val * 10 + (c - '0');
      have = 1;
    } else if (c == ';') {
      sgr_apply(st, have ? val : 0);
      val = 0;
      have = 0;
    } else if (c == 'm') {
      sgr_apply(st, have ? val : 0);
      return i;
    } else {
      return 0;
    }
  }
  return 0;
}

static int put_wc(WINDOW *win, int y, int col, wchar_t wc, int attrs) {
  cchar_t cc;
  wchar_t wstr[2] = {wc, 0};
  short pair = (short)PAIR_NUMBER(attrs);
  attr_t a = (attr_t)(attrs & ~(attr_t)A_COLOR);
  if (setcchar(&cc, wstr, a, pair, NULL) == ERR) {
    if (wc < 128)
      mvwaddch(win, y, col, (chtype)wc | (chtype)attrs);
    else
      mvwaddstr(win, y, col, "?");
    return 1;
  }
  mvwadd_wch(win, y, col, &cc);
  return utf8_width(wc);
}

/* Flatten blocks into display lines (plain text with optional ANSI in body). */
typedef struct {
  char *text; /* owned line content (may include ANSI) */
  int pair;   /* base color pair for whole line (0 = default) */
  int bold;
  int dim;
  int indent; /* leading columns already accounted in text */
} dline_t;

typedef struct {
  dline_t *lines;
  int n;
  int cap;
} dlines_t;

static void dlines_free(dlines_t *dl) {
  if (!dl)
    return;
  for (int i = 0; i < dl->n; i++)
    free(dl->lines[i].text);
  free(dl->lines);
  dl->lines = NULL;
  dl->n = dl->cap = 0;
}

static int dlines_push(dlines_t *dl, const char *text, int pair, int bold,
                       int dim) {
  if (dl->n >= dl->cap) {
    int nc = dl->cap ? dl->cap * 2 : 256;
    dline_t *ni = realloc(dl->lines, (size_t)nc * sizeof(dline_t));
    if (!ni)
      return -1;
    dl->lines = ni;
    dl->cap = nc;
  }
  dline_t *L = &dl->lines[dl->n++];
  L->text = xstrdup(text ? text : "");
  L->pair = pair;
  L->bold = bold;
  L->dim = dim;
  L->indent = 0;
  return 0;
}

static void push_wrapped(dlines_t *dl, const char *prefix, const char *body,
                         int width, int pair, int bold, int dim, int ansi) {
  (void)ansi;
  char line[4096];
  int pref_cols = prefix ? utf8_cols(prefix, strlen(prefix)) : 0;
  int body_w = width - pref_cols;
  if (body_w < 8)
    body_w = 8;

  if (!body || !body[0]) {
    snprintf(line, sizeof(line), "%s", prefix ? prefix : "");
    dlines_push(dl, line, pair, bold, dim);
    return;
  }

  /* Walk body; for ANSI text, wrap on visible columns skipping SGR. */
  size_t n = strlen(body);
  size_t i = 0;
  int first = 1;
  while (i < n && dl->n < MAX_RENDER_LINES) {
    size_t start = i;
    int col = 0;
    while (i < n) {
      size_t sg = 0;
      if ((unsigned char)body[i] == 0x1b) {
        sty_t dummy = {0};
        sg = sgr_parse(body + i, n - i, &dummy);
        if (!sg)
          sg = ansi_skip(body + i, n - i);
        if (sg) {
          i += sg;
          continue;
        }
      }
      if (body[i] == '\n') {
        i++;
        break;
      }
      wchar_t wc;
      size_t eaten;
      utf8_decode(body + i, n - i, &wc, &eaten);
      int cw = utf8_width(wc);
      if (col + cw > body_w && col > 0)
        break;
      col += cw;
      i += eaten;
      if (col >= body_w)
        break;
    }
    size_t chunk = i - start;
    /* trim trailing newline already consumed */
    if (chunk > 0 && body[start + chunk - 1] == '\n')
      chunk--;
    if (first && prefix) {
      if (chunk + strlen(prefix) + 1 < sizeof(line)) {
        memcpy(line, prefix, strlen(prefix));
        memcpy(line + strlen(prefix), body + start, chunk);
        line[strlen(prefix) + chunk] = 0;
      } else {
        snprintf(line, sizeof(line), "%s", prefix);
      }
      first = 0;
    } else {
      /* continuation indent matching prefix visual width */
      int pad = pref_cols;
      if (pad < 0)
        pad = 0;
      if (pad > 40)
        pad = 40;
      memset(line, ' ', (size_t)pad);
      if (chunk + (size_t)pad + 1 < sizeof(line)) {
        memcpy(line + pad, body + start, chunk);
        line[pad + chunk] = 0;
      } else {
        line[pad] = 0;
      }
    }
    dlines_push(dl, line, pair, bold, dim);
    if (i < n && body[i - 1] != '\n' && col >= body_w) {
      /* soft wrap — already advanced */
    }
  }
}

static void push_body_preview(dlines_t *dl, const char *body, int width,
                              int pair, int expanded, int max_lines) {
  if (!body || !body[0])
    return;
  if (expanded) {
    push_wrapped(dl, "  ", body, width, pair, 0, 1, 0);
    return;
  }
  const char *p = body;
  int shown = 0;
  while (*p && shown < max_lines) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    char tmp[1024];
    if (len >= sizeof(tmp))
      len = sizeof(tmp) - 1;
    memcpy(tmp, p, len);
    tmp[len] = 0;
    push_wrapped(dl, "  ", tmp, width, pair, 0, 1, 0);
    shown++;
    if (!nl)
      break;
    p = nl + 1;
  }
  if (*p)
    dlines_push(dl, "  …", pair, 0, 1);
}

static int body_looks_like_diff(const char *body) {
  if (!body || !body[0])
    return 0;
  return strstr(body, "\n--- ") || strstr(body, "\n+++ ") ||
         strstr(body, "\n@@ ") || strstr(body, "\n@@-") ||
         strncmp(body, "--- ", 4) == 0 || strncmp(body, "diff ", 5) == 0 ||
         strstr(body, "\n--- a/") || strstr(body, "\n+++ b/");
}

static void diff_extract_path(const char *body, const char *fallback,
                              char *out, size_t out_sz) {
  if (!out || out_sz == 0)
    return;
  out[0] = 0;
  if (body) {
    const char *p = body;
    while (*p) {
      const char *nl = strchr(p, '\n');
      size_t len = nl ? (size_t)(nl - p) : strlen(p);
      if (len > 6 && strncmp(p, "wrote ", 6) == 0) {
        const char *s = p + 6;
        size_t n = len - 6;
        /* trim " (N bytes)" */
        const char *sp = memchr(s, ' ', n);
        if (sp)
          n = (size_t)(sp - s);
        if (n >= out_sz)
          n = out_sz - 1;
        memcpy(out, s, n);
        out[n] = 0;
        return;
      }
      if (len > 6 && strncmp(p, "+++ b/", 6) == 0) {
        size_t n = len - 6;
        if (n >= out_sz)
          n = out_sz - 1;
        memcpy(out, p + 6, n);
        out[n] = 0;
        return;
      }
      if (len > 6 && strncmp(p, "--- a/", 6) == 0) {
        size_t n = len - 6;
        if (n >= out_sz)
          n = out_sz - 1;
        memcpy(out, p + 6, n);
        out[n] = 0;
        /* keep scanning for +++ / wrote */
      }
      if (!nl)
        break;
      p = nl + 1;
    }
  }
  if (!out[0] && fallback && fallback[0]) {
    snprintf(out, out_sz, "%s", fallback);
  }
}

static int parse_hunk_at(const char *line, int *old_ln, int *new_ln) {
  /* @@ -old[,n] +new[,n] @@ */
  if (line[0] != '@' || line[1] != '@')
    return 0;
  const char *p = line;
  while (*p && *p != '-')
    p++;
  if (*p != '-')
    return 0;
  p++;
  int o = 0, n = 0;
  if (sscanf(p, "%d", &o) != 1)
    return 0;
  while (*p && *p != '+')
    p++;
  if (*p != '+')
    return 0;
  p++;
  if (sscanf(p, "%d", &n) != 1)
    return 0;
  if (old_ln)
    *old_ln = o;
  if (new_ln)
    *new_ln = n;
  return 1;
}

typedef struct {
  int additions;
  int deletions;
  int content_lines;
} diff_stats_t;

static void diff_count_stats(const char *body, diff_stats_t *st) {
  memset(st, 0, sizeof(*st));
  if (!body)
    return;
  const char *p = body;
  while (*p) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    if (len == 0) {
      /* empty */
    } else if (strncmp(p, "---", 3) == 0 || strncmp(p, "+++", 3) == 0 ||
               strncmp(p, "diff ", 5) == 0 || strncmp(p, "index ", 6) == 0 ||
               strncmp(p, "@@", 2) == 0 || strncmp(p, "wrote ", 6) == 0 ||
               (p[0] == '[' && strstr(p, "tool "))) {
      /* skip meta */
    } else if (p[0] == '+') {
      st->additions++;
      st->content_lines++;
    } else if (p[0] == '-') {
      st->deletions++;
      st->content_lines++;
    } else if (p[0] == ' ' || p[0] == '\\') {
      st->content_lines++;
    }
    if (!nl)
      break;
    p = nl + 1;
  }
}

/* OpenCode-style: strip ---/+++/@@, line numbers, add/del backgrounds. */
static void push_structured_diff(dlines_t *dl, const char *body, int width,
                                 int unlimited, int fold_limit) {
  if (!body || !body[0])
    return;
  int old_ln = 0, new_ln = 0;
  int shown = 0;
  int total_content = 0;
  /* First pass: count content lines for fold message */
  {
    diff_stats_t st;
    diff_count_stats(body, &st);
    total_content = st.content_lines;
  }
  int limit = unlimited ? 1000000 : fold_limit;
  if (limit < 1)
    limit = 1;

  const char *p = body;
  while (*p) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    char raw[1024];
    if (len >= sizeof(raw))
      len = sizeof(raw) - 1;
    memcpy(raw, p, len);
    raw[len] = 0;

    int skip = 0;
    if (raw[0] == 0)
      skip = 1;
    else if (strncmp(raw, "wrote ", 6) == 0)
      skip = 1;
    else if (raw[0] == '[' && strstr(raw, "tool "))
      skip = 1;
    else if (strncmp(raw, "---", 3) == 0 || strncmp(raw, "+++", 3) == 0 ||
             strncmp(raw, "diff ", 5) == 0 || strncmp(raw, "index ", 6) == 0)
      skip = 1;
    else if (strncmp(raw, "@@", 2) == 0) {
      parse_hunk_at(raw, &old_ln, &new_ln);
      skip = 1;
    } else if (raw[0] == '\\') {
      /* "\ No newline at end of file" */
      skip = 1;
    }

    if (!skip && (raw[0] == '+' || raw[0] == '-' || raw[0] == ' ')) {
      if (shown >= limit) {
        /* keep counting via total_content; stop emitting */
        break;
      }
      char kind = raw[0];
      const char *content = raw + 1;
      int lnum = 0;
      char mark = ' ';
      int pair = CP_DIFF_CTX;
      if (kind == '+') {
        lnum = new_ln++;
        mark = '+';
        pair = CP_DIFF_ADD;
      } else if (kind == '-') {
        lnum = old_ln++;
        mark = '-';
        pair = CP_DIFF_DEL;
      } else {
        lnum = new_ln;
        old_ln++;
        new_ln++;
        mark = ' ';
        pair = CP_DIFF_CTX;
      }

      char line[1200];
      /* │  12+│ content  — left border + gutter + body */
      int body_w = width - 8;
      if (body_w < 8)
        body_w = 8;
      char clipped[1024];
      size_t clen = strlen(content);
      /* column-clip roughly by bytes for MVP */
      if ((int)clen > body_w) {
        int keep = body_w > 3 ? body_w - 3 : body_w;
        memcpy(clipped, content, (size_t)keep);
        if (body_w > 3)
          memcpy(clipped + keep, "...", 4);
        else
          clipped[keep] = 0;
        content = clipped;
      }
      snprintf(line, sizeof(line), "│%4d%c│ %s", lnum, mark, content);
      /* Pad to width so row background fills like OpenCode. */
      {
        int cols = utf8_cols(line, strlen(line));
        size_t llen = strlen(line);
        while (cols < width && llen + 1 < sizeof(line)) {
          line[llen++] = ' ';
          line[llen] = 0;
          cols++;
        }
      }
      dlines_push(dl, line, pair, kind != ' ', 0);
      shown++;
    }

    if (!nl)
      break;
    p = nl + 1;
  }

  if (!unlimited && total_content > shown) {
    char more[96];
    snprintf(more, sizeof(more), "│ … %d more lines · /details",
             total_content - shown);
    dlines_push(dl, more, CP_MUTED, 0, 1);
  }
}

static void push_diff_or_body(dlines_t *dl, const char *body, int width,
                              int default_pair, int expanded, int max_lines,
                              int details_all) {
  if (!body || !body[0])
    return;
  if (!body_looks_like_diff(body)) {
    push_body_preview(dl, body, width, default_pair, expanded || details_all,
                      max_lines);
    return;
  }
  /* Auto-expanded write cards still fold at DIFF_FOLD_LINES unless /details. */
  int unlimited = details_all;
  int fold = expanded ? DIFF_FOLD_LINES : max_lines;
  if (!expanded && !details_all)
    fold = 0; /* title-only when collapsed */
  if (fold == 0 && !unlimited)
    return;
  push_structured_diff(dl, body, width, unlimited, fold);
}

static void block_to_lines(const block_t *b, int width, int details_all,
                           dlines_t *dl) {
  char prefix[128];
  char head[512];

  switch (b->kind) {
  case BLK_USER:
    snprintf(prefix, sizeof(prefix), "┃ ");
    dlines_push(dl, "┃ You", CP_PRIMARY, 1, 0);
    push_wrapped(dl, prefix, b->body ? b->body : "", width, CP_PRIMARY, 0, 0,
                 0);
    dlines_push(dl, "", 0, 0, 0);
    break;

  case BLK_ASSISTANT: {
    dlines_push(dl, "┃ Assistant", CP_ASSIST, 1, 0);
    const char *src = b->render ? b->render : (b->body ? b->body : "");
    push_wrapped(dl, "┃ ", src, width, CP_ASSIST, 0, 0, 1);
    dlines_push(dl, "", 0, 0, 0);
    break;
  }

  case BLK_THINK:
    if (b->expanded) {
      snprintf(head, sizeof(head), "▼ %s", b->title ? b->title : "Thought");
      dlines_push(dl, head, CP_MUTED, 0, 1);
      push_wrapped(dl, "  ", b->body ? b->body : "", width, CP_MUTED, 0, 1, 0);
    } else {
      /* One-liner: title + truncated body hint */
      const char *body = b->body ? b->body : "";
      size_t bl = strlen(body);
      while (bl > 0 && (body[bl - 1] == '\n' || body[bl - 1] == ' '))
        bl--;
      char one[200];
      size_t take = bl > 60 ? 60 : bl;
      /* skip to first non-space for preview */
      size_t off = 0;
      while (off < take && (body[off] == ' ' || body[off] == '\n'))
        off++;
      snprintf(one, sizeof(one), "▶ %s  %.*s%s",
               b->title ? b->title : "Thought", (int)(take > off ? take - off : 0),
               body + off, bl > 60 ? "…" : "");
      dlines_push(dl, one, CP_MUTED, 0, 1);
    }
    break;

  case BLK_TOOL: {
    const char *px = tool_prefix(b->tool_name);
    int exp = details_all || b->expanded;
    int denied = (strncmp(b->meta, "denied", 6) == 0);
    int is_write = (strcmp(b->tool_name, "write_file") == 0);
    int is_patch = (strcmp(b->tool_name, "apply_patch") == 0);
    int is_file_edit = is_write || is_patch;
    int done = (strncmp(b->meta, "exit=", 5) == 0) ||
               (strcmp(b->meta, "done") == 0) ||
               (b->body && body_looks_like_diff(b->body));

    if (is_file_edit && !denied) {
      char path[256];
      diff_extract_path(b->body, b->title, path, sizeof(path));
      if (!path[0] && b->title && b->title[0])
        snprintf(path, sizeof(path), "%s", b->title);
      if (!path[0])
        snprintf(path, sizeof(path), "file");

      diff_stats_t st = {0};
      if (b->body)
        diff_count_stats(b->body, &st);

      char head[512];
      if (done) {
        /* OpenCode: ← Wrote path / ← Edit path  +N -M */
        snprintf(head, sizeof(head),
                 "│ ← %s %s   \033[32m+%d\033[0m  \033[31m-%d\033[0m",
                 is_write ? "Wrote" : "Edit", path, st.additions, st.deletions);
      } else {
        snprintf(head, sizeof(head), "│ ← %s %s  %s",
                 is_write ? "Write" : "Edit", path,
                 b->meta[0] ? b->meta : "…");
      }
      dlines_push(dl, head, CP_MUTED, 0, 0);
      if (done || exp)
        push_diff_or_body(dl, b->body, width, CP_MUTED, b->expanded,
                          TOOL_PREVIEW_LINES, details_all);
    } else {
      char status_short[96];
      status_short[0] = 0;
      if (denied) {
        snprintf(status_short, sizeof(status_short), "denied");
      } else if (strncmp(b->meta, "exit=", 5) == 0) {
        snprintf(status_short, sizeof(status_short), "done  %.80s", b->meta);
      } else if (b->meta[0]) {
        snprintf(status_short, sizeof(status_short), "%.80s", b->meta);
      }
      snprintf(head, sizeof(head), "%s %s  %s%s%s", px,
               b->tool_name[0] ? b->tool_name : "tool",
               b->title ? b->title : "",
               status_short[0] ? "  " : "", status_short);
      dlines_push(dl, head, denied ? CP_ERROR : CP_TOOL, 1, 0);
      push_diff_or_body(dl, b->body, width, denied ? CP_ERROR : CP_MUTED, exp,
                        TOOL_PREVIEW_LINES, details_all);
    }
    break;
  }

  case BLK_STATUS:
  case BLK_SYSTEM:
    snprintf(head, sizeof(head), "%s%s%s", b->title ? b->title : "",
             (b->title && b->body && b->body[0]) ? " " : "",
             b->body ? b->body : "");
    dlines_push(dl, head, CP_MUTED, 0, 1);
    break;
  }
}

static void build_display(tui_t *t, dlines_t *dl, int width) {
  dlines_free(dl);
  dl->lines = NULL;
  dl->n = dl->cap = 0;
  for (int i = 0; i < t->hist.n; i++)
    block_to_lines(&t->hist.items[i], width, t->details_all, dl);
  if (t->as_live)
    block_to_lines(&t->live, width, t->details_all, dl);
}

static void draw_ansi_line(WINDOW *win, int y, int maxw, const char *s,
                           int base_pair, int base_bold, int base_dim) {
  sty_t sty = {0};
  sty.pair = base_pair;
  if (base_bold)
    sty.attrs |= A_BOLD;
  if (base_dim)
    sty.attrs |= A_DIM;
  int col = 0;
  size_t n = s ? strlen(s) : 0;
  size_t i = 0;
  while (i < n && col < maxw) {
    size_t sg = sgr_parse(s + i, n - i, &sty);
    if (sg) {
      i += sg;
      continue;
    }
    size_t skip = ansi_skip(s + i, n - i);
    if (skip) {
      i += skip;
      continue;
    }
    wchar_t wc;
    size_t eaten;
    utf8_decode(s + i, n - i, &wc, &eaten);
    int cw = utf8_width(wc);
    if (col + cw > maxw)
      break;
    int attrs = sty.attrs;
    if (sty.pair && has_colors())
      attrs |= COLOR_PAIR(sty.pair);
    else if (base_pair && has_colors())
      attrs |= COLOR_PAIR(base_pair);
    put_wc(win, y, col, wc, attrs);
    col += cw;
    i += eaten;
  }
}

static void draw_header(tui_t *t) {
  if (!t->header)
    return;
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  werase(t->header);
  if (has_colors())
    wbkgd(t->header, COLOR_PAIR(CP_HEADER));
  char sid[16] = {0};
  short_session_id(t, sid, sizeof(sid));
  if (cfg)
    mvwprintw(t->header, 0, 1, " CST-Agent · %s · %s ", cfg->model,
              sid[0] ? sid : "—");
  else
    mvwprintw(t->header, 0, 1, " CST-Agent ");
  wrefresh(t->header);
}

static void draw_status(tui_t *t) {
  if (!t->status)
    return;
  werase(t->status);
  if (has_colors())
    wbkgd(t->status, COLOR_PAIR(CP_STATUS));
  const char *msg = t->status_msg[0] ? t->status_msg : "ready";
  size_t n = strlen(msg);
  size_t fit = utf8_fit_cols(msg, n, t->cols > 2 ? t->cols - 2 : 1);
  mvwaddnstr(t->status, 0, 1, msg, (int)fit);
  wrefresh(t->status);
}

static void draw_input(tui_t *t) {
  if (!t->input)
    return;
  werase(t->input);
  if (has_colors())
    wbkgd(t->input, COLOR_PAIR(CP_INPUT));

  int h = t->input_rows > 0 ? t->input_rows : 1;
  int maxw = t->cols - 4;
  if (maxw < 8)
    maxw = 8;

  /* Split inbuf into visual lines (soft wrap by cols + hard \n). */
  const char *s = t->inbuf;
  size_t n = t->in_len;
  int line = 0;
  int col = 3;
  mvwaddstr(t->input, 0, 0, " > ");
  size_t i = 0;
  int cur_line = 0, cur_col = 3;
  /* Track cursor at end of buffer for simplicity. */
  while (i < n && line < h) {
    if (s[i] == '\n') {
      line++;
      col = 3;
      if (line < h)
        mvwaddstr(t->input, line, 0, "   ");
      i++;
      cur_line = line < h ? line : h - 1;
      cur_col = 3;
      continue;
    }
    wchar_t wc;
    size_t eaten;
    utf8_decode(s + i, n - i, &wc, &eaten);
    int cw = utf8_width(wc);
    if (col + cw > t->cols - 1 && col > 3) {
      line++;
      col = 3;
      if (line < h)
        mvwaddstr(t->input, line, 0, "   ");
    }
    if (line >= h)
      break;
    put_wc(t->input, line, col, wc, has_colors() ? COLOR_PAIR(CP_INPUT) : 0);
    col += cw;
    i += eaten;
    cur_line = line;
    cur_col = col;
  }
  if (cur_col >= t->cols)
    cur_col = t->cols - 1;
  if (cur_line >= h)
    cur_line = h - 1;
  wmove(t->input, cur_line, cur_col);
  wrefresh(t->input);
}

static void draw_log(tui_t *t) {
  if (!t->logw)
    return;
  werase(t->logw);
  if (has_colors())
    wbkgd(t->logw, COLOR_PAIR(CP_PANEL));
  int h, w;
  getmaxyx(t->logw, h, w);
  if (h < 1 || w < 1)
    return;

  dlines_t dl = {0};
  build_display(t, &dl, w);
  int total = dl.n > 0 ? dl.n : 1;
  int max_scroll = total - h;
  if (max_scroll < 0)
    max_scroll = 0;
  if (t->log_scroll > max_scroll)
    t->log_scroll = max_scroll;
  if (t->log_scroll < 0)
    t->log_scroll = 0;
  int start = total - h - t->log_scroll;
  if (start < 0)
    start = 0;

  for (int row = 0; row < h; row++) {
    int li = start + row;
    if (li < 0 || li >= dl.n)
      continue;
    dline_t *L = &dl.lines[li];
    draw_ansi_line(t->logw, row, w, L->text, L->pair, L->bold, L->dim);
  }
  dlines_free(&dl);
  wrefresh(t->logw);
}

static void redraw_all(tui_t *t) {
  theme_paint_root();
  draw_header(t);
  draw_log(t);
  draw_status(t);
  draw_input(t);
}

/* --- session reload ------------------------------------------------------- */

static void push_system_line(tui_t *t, const char *fmt, ...) {
  char tmp[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  block_t *b = blocks_push(&t->hist);
  if (!b)
    return;
  b->kind = BLK_SYSTEM;
  block_set_body(b, tmp, strlen(tmp));
}

static void print_welcome(tui_t *t) {
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  push_system_line(t, "Welcome to CST-Agent");
  push_system_line(
      t, "Commands: /new /session /model /compact /details /help  |  wheel");
  push_system_line(t, "Tab/t Thought · Enter tool/send · Ctrl+N newline · ↑↓ hist");
  push_system_line(t, "Esc cancel · busy Enter queues · perm y/n/a=always");
  if (cfg)
    push_system_line(t, "Model %s @ %s", cfg->model, cfg->api_base);
  push_system_line(t, "");
}

static void reload_hist_from_session(tui_t *t) {
  live_end_cleanup(t);
  blocks_clear(&t->hist);
  t->log_scroll = 0;
  t->think_idx = -1;
  t->last_tool_idx = -1;
  t->focus_think_idx = -1;

  print_welcome(t);

  cst_session_t *s = cst_agent_session(t->agent);
  if (!s)
    return;
  int n = cst_session_count(s);
  int non_sys = 0;
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (m && m->role != CST_ROLE_SYSTEM)
      non_sys++;
  }
  int skip = non_sys > REPLAY_MSGS ? non_sys - REPLAY_MSGS : 0;
  int seen = 0;
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (!m || m->role == CST_ROLE_SYSTEM)
      continue;
    if (seen++ < skip)
      continue;
    block_t *b = blocks_push(&t->hist);
    if (!b)
      continue;
    if (m->role == CST_ROLE_USER) {
      b->kind = BLK_USER;
      block_set_title(b, "You");
      block_set_body(b, m->content ? m->content : "",
                     m->content ? strlen(m->content) : 0);
      b->expanded = 1;
    } else if (m->role == CST_ROLE_ASSISTANT) {
      b->kind = BLK_ASSISTANT;
      block_set_title(b, "Assistant");
      if (m->content)
        block_set_body(b, m->content, strlen(m->content));
      b->expanded = 1;
      block_render_assistant(b);
    } else if (m->role == CST_ROLE_TOOL) {
      b->kind = BLK_TOOL;
      snprintf(b->tool_name, sizeof(b->tool_name), "%s",
               m->tool_name[0] ? m->tool_name : "tool");
      snprintf(b->tool_id, sizeof(b->tool_id), "%s", m->tool_call_id);
      snprintf(b->meta, sizeof(b->meta), "done");
      if (m->content)
        block_set_body(b, m->content, strlen(m->content));
      {
        char path[256];
        diff_extract_path(m->content, NULL, path, sizeof(path));
        block_set_title(b, path[0] ? path : "");
      }
      /* OpenCode: write/edit cards open (still fold at DIFF_FOLD_LINES). */
      if (strcmp(b->tool_name, "write_file") == 0 ||
          strcmp(b->tool_name, "apply_patch") == 0)
        b->expanded = 1;
      else
        b->expanded = 0;
      t->last_tool_idx = t->hist.n - 1;
    }
  }
}

/* --- layout --------------------------------------------------------------- */

static int input_visual_rows(const tui_t *t) {
  if (t->in_len == 0)
    return 1;
  int rows = 1;
  int col = 3;
  size_t i = 0;
  while (i < t->in_len) {
    if (t->inbuf[i] == '\n') {
      rows++;
      col = 3;
      i++;
      continue;
    }
    wchar_t wc;
    size_t eaten;
    utf8_decode(t->inbuf + i, t->in_len - i, &wc, &eaten);
    int cw = utf8_width(wc);
    if (col + cw > t->cols - 1 && col > 3) {
      rows++;
      col = 3;
    }
    col += cw;
    i += eaten;
  }
  if (rows < 1)
    rows = 1;
  if (rows > INPUT_MAX_ROWS)
    rows = INPUT_MAX_ROWS;
  return rows;
}

static void layout(tui_t *t) {
  getmaxyx(stdscr, t->rows, t->cols);
  theme_paint_root();
  if (t->header)
    delwin(t->header);
  if (t->logw)
    delwin(t->logw);
  if (t->status)
    delwin(t->status);
  if (t->input)
    delwin(t->input);

  t->input_rows = input_visual_rows(t);
  int chrome = 1 + 1 + t->input_rows; /* header + status + input */
  if (chrome >= t->rows)
    chrome = t->rows - 1;
  int log_h = t->rows - chrome;
  if (log_h < 1)
    log_h = 1;

  t->header = newwin(1, t->cols, 0, 0);
  t->logw = newwin(log_h, t->cols, 1, 0);
  t->status = newwin(1, t->cols, 1 + log_h, 0);
  t->input = newwin(t->input_rows, t->cols, 1 + log_h + 1, 0);
  if (has_colors()) {
    wbkgdset(t->header, COLOR_PAIR(CP_HEADER));
    wbkgdset(t->logw, COLOR_PAIR(CP_PANEL));
    wbkgdset(t->status, COLOR_PAIR(CP_STATUS));
    wbkgdset(t->input, COLOR_PAIR(CP_INPUT));
  }
  scrollok(t->logw, FALSE);
  keypad(t->input, TRUE);
  mousemask(ALL_MOUSE_EVENTS | REPORT_MOUSE_POSITION, NULL);
  mouseinterval(0);
}

static void redraw_all(tui_t *t);
static int start_turn(tui_t *t, char *prompt); /* takes ownership of prompt */

static void layout_maybe_grow_input(tui_t *t) {
  int need = input_visual_rows(t);
  if (need != t->input_rows) {
    layout(t);
    wtimeout(t->input, 80);
    redraw_all(t);
  } else {
    draw_input(t);
  }
}

static void input_put_wc(tui_t *t, wchar_t wc) {
  char mb[8];
  mbstate_t st;
  memset(&st, 0, sizeof(st));
  size_t n = wcrtomb(mb, wc, &st);
  if (n == (size_t)-1 || n == 0)
    return;
  if (t->in_len + n >= INPUT_CAP)
    return;
  memcpy(t->inbuf + t->in_len, mb, n);
  t->in_len += n;
  t->inbuf[t->in_len] = 0;
  t->hist_browse = -1;
}

static void input_put_byte(tui_t *t, char ch) {
  if (t->in_len + 1 >= INPUT_CAP)
    return;
  t->inbuf[t->in_len++] = ch;
  t->inbuf[t->in_len] = 0;
  t->hist_browse = -1;
}

static void prompt_hist_push(tui_t *t, const char *prompt) {
  if (!prompt || !prompt[0])
    return;
  if (t->prompt_hist_n >= PROMPT_HIST_CAP) {
    free(t->prompt_hist[0]);
    memmove(t->prompt_hist, t->prompt_hist + 1,
            (PROMPT_HIST_CAP - 1) * sizeof(char *));
    t->prompt_hist_n = PROMPT_HIST_CAP - 1;
  }
  t->prompt_hist[t->prompt_hist_n++] = strdup(prompt);
  t->hist_browse = -1;
}

static void hist_load_into_input(tui_t *t, int idx) {
  if (idx < 0 || idx >= t->prompt_hist_n)
    return;
  const char *s = t->prompt_hist[idx];
  snprintf(t->inbuf, sizeof(t->inbuf), "%s", s ? s : "");
  t->in_len = strlen(t->inbuf);
  t->hist_browse = idx;
}

static int queue_push(tui_t *t, const char *prompt) {
  if (!prompt || !prompt[0])
    return -1;
  if (t->queue_n >= QUEUE_CAP)
    return -1;
  t->queue[t->queue_n] = strdup(prompt);
  if (!t->queue[t->queue_n])
    return -1;
  t->queue_n++;
  return 0;
}

static char *queue_pop(tui_t *t) {
  if (t->queue_n <= 0)
    return NULL;
  char *p = t->queue[0];
  memmove(t->queue, t->queue + 1, (size_t)(t->queue_n - 1) * sizeof(char *));
  t->queue_n--;
  t->queue[t->queue_n] = NULL;
  return p;
}

static void queue_free_all(tui_t *t) {
  for (int i = 0; i < t->queue_n; i++) {
    free(t->queue[i]);
    t->queue[i] = NULL;
  }
  t->queue_n = 0;
}

static int perm_is_always(const tui_t *t, const char *tool) {
  if (!tool)
    return 0;
  if (strcmp(tool, "run_shell") == 0)
    return t->always_shell;
  if (strcmp(tool, "write_file") == 0 || strcmp(tool, "apply_patch") == 0)
    return t->always_write;
  return 0;
}

static void perm_set_always(tui_t *t, const char *tool) {
  if (!tool)
    return;
  if (strcmp(tool, "run_shell") == 0)
    t->always_shell = 1;
  else if (strcmp(tool, "write_file") == 0 || strcmp(tool, "apply_patch") == 0)
    t->always_write = 1;
}

/* --- hooks (may run on worker thread) ------------------------------------- */

static void on_status(const char *msg, void *ud) {
  tui_t *t = ud;
  tui_lock(t);
  set_status_locked(t, msg);
  tui_unlock(t);
}

static void on_assistant_delta(const char *text, size_t len, void *ud) {
  tui_t *t = ud;
  tui_lock(t);
  collapse_open_think(t);
  if (!t->as_live)
    live_begin(t);
  live_feed(t, text, len);
  t->log_scroll = 0;
  set_status_locked(t, "streaming…");
  tui_mark_dirty(t);
  tui_unlock(t);
}

static void on_think_delta(const char *text, size_t len, void *ud) {
  tui_t *t = ud;
  tui_lock(t);
  if (t->think_idx < 0) {
    block_t *b = blocks_push(&t->hist);
    if (b) {
      b->kind = BLK_THINK;
      block_set_title(b, "Thinking…");
      b->expanded = 1;
      t->think_idx = t->hist.n - 1;
      t->focus_think_idx = t->think_idx;
      clock_gettime(CLOCK_MONOTONIC, &t->think_t0);
      t->think_timing = 1;
    }
  }
  if (t->think_idx >= 0 && t->think_idx < t->hist.n && text && len)
    block_append_body(&t->hist.items[t->think_idx], text, len);
  set_status_locked(t, "thinking…");
  t->log_scroll = 0;
  tui_mark_dirty(t);
  tui_unlock(t);
}

static void on_tool_event(const char *phase, const ctl_tool_call_t *call,
                          const char *detail, void *ud) {
  tui_t *t = ud;
  tui_lock(t);
  collapse_open_think(t);
  if (t->as_live &&
      (strcmp(phase, "open") == 0 || strcmp(phase, "ready") == 0))
    live_seal(t);
  if (!call) {
    tui_unlock(t);
    return;
  }

  int idx = find_tool_block(t, call->id);
  block_t *b = NULL;
  if (idx < 0) {
    b = blocks_push(&t->hist);
    if (!b) {
      tui_unlock(t);
      return;
    }
    b->kind = BLK_TOOL;
    snprintf(b->tool_name, sizeof(b->tool_name), "%s", call->name);
    snprintf(b->tool_id, sizeof(b->tool_id), "%s", call->id);
    b->expanded = 0;
    idx = t->hist.n - 1;
  } else {
    b = &t->hist.items[idx];
  }
  t->last_tool_idx = idx;

  char args[160];
  tool_arg_summary(call, args, sizeof(args));
  block_set_title(b, args);

  if (strcmp(phase, "open") == 0) {
    snprintf(b->meta, sizeof(b->meta), "pending");
    set_status_locked(t, "tool pending…");
  } else if (strcmp(phase, "arg") == 0) {
    snprintf(b->meta, sizeof(b->meta), "args…");
  } else if (strcmp(phase, "ready") == 0) {
    snprintf(b->meta, sizeof(b->meta), "ready");
    set_status_locked(t, "tool confirmed");
  } else if (strcmp(phase, "run") == 0) {
    snprintf(b->meta, sizeof(b->meta), "running");
    set_status_locked(t, "running tool…");
  } else if (strcmp(phase, "denied") == 0) {
    snprintf(b->meta, sizeof(b->meta), "denied");
    block_set_body(b, "denied by user", strlen("denied by user"));
    set_status_locked(t, "tool denied");
  } else if (strcmp(phase, "done") == 0) {
    snprintf(b->meta, sizeof(b->meta), "%s", detail ? detail : "done");
    attach_tool_output_from_session(t, b);
    /* Auto-expand write/patch cards so diffs are visible like OpenCode. */
    if (strcmp(call->name, "write_file") == 0 ||
        strcmp(call->name, "apply_patch") == 0)
      b->expanded = 1;
    set_status_locked(t, "tool done");
  }

  t->log_scroll = 0;
  tui_mark_dirty(t);
  tui_unlock(t);
}

static int on_permission(const char *tool_name, const char *detail, void *ud) {
  tui_t *t = ud;

  tui_lock(t);
  if (perm_is_always(t, tool_name)) {
    tui_unlock(t);
    return 1;
  }
  t->awaiting_perm = 1;
  t->perm_ask = 1;
  t->perm_ans = -1;
  snprintf(t->perm_tool, sizeof(t->perm_tool), "%s",
           tool_name ? tool_name : "tool");
  snprintf(t->perm_detail, sizeof(t->perm_detail), "%s",
           detail ? detail : "");
  {
    char msg[480];
    snprintf(msg, sizeof(msg), "Allow %s? [y/n/a] a=always  %.280s",
             t->perm_tool, t->perm_detail);
    set_status_locked(t, msg);
  }
  tui_unlock(t);

  for (;;) {
    tui_lock(t);
    int ans = t->perm_ans;
    tui_unlock(t);
    if (ans >= 0) {
      tui_lock(t);
      t->awaiting_perm = 0;
      t->perm_ask = 0;
      tui_unlock(t);
      return ans;
    }
    usleep(20000);
  }
}

/* --- modal picker (↑↓ Enter Esc) ------------------------------------------ */

/* items: n rows of labels (each ≤127 chars). Returns index or -1. */
static int picker_run(tui_t *t, const char *title, char items[][128], int n,
                      int cur_idx) {
  if (n <= 0)
    return -1;
  if (cur_idx < 0 || cur_idx >= n)
    cur_idx = 0;

  int sel = cur_idx;
  int top = 0;
  wtimeout(stdscr, -1);
  keypad(stdscr, TRUE);
  curs_set(0);

  for (;;) {
    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    int box_h = rows > 4 ? rows - 2 : rows;
    if (box_h > n + 2)
      box_h = n + 2;
    if (box_h < 3)
      box_h = rows > 0 ? rows : 3;
    int visible = box_h - 2;
    if (visible < 1)
      visible = 1;
    if (sel < top)
      top = sel;
    if (sel >= top + visible)
      top = sel - visible + 1;

    werase(stdscr);
    if (has_colors())
      wbkgd(stdscr, COLOR_PAIR(CP_PANEL));
    mvprintw(0, 1, "%s  (↑↓ Enter · Esc cancel)", title ? title : "Select");
    for (int i = 0; i < visible && top + i < n; i++) {
      int idx = top + i;
      int y = 1 + i;
      if (idx == sel) {
        if (has_colors())
          attron(COLOR_PAIR(CP_PRIMARY) | A_BOLD);
        else
          attron(A_REVERSE);
      } else if (has_colors()) {
        attron(COLOR_PAIR(CP_MUTED));
      }
      mvprintw(y, 2, "%s %.*s", idx == cur_idx ? "*" : " ", cols - 6,
               items[idx]);
      if (idx == sel) {
        if (has_colors())
          attroff(COLOR_PAIR(CP_PRIMARY) | A_BOLD);
        else
          attroff(A_REVERSE);
      } else if (has_colors()) {
        attroff(COLOR_PAIR(CP_MUTED));
      }
    }
    refresh();

    wint_t wch = 0;
    int rc = get_wch(&wch);
    if (rc == ERR)
      continue;
    if (rc == KEY_CODE_YES) {
      if (wch == KEY_UP) {
        if (sel > 0)
          sel--;
        continue;
      }
      if (wch == KEY_DOWN) {
        if (sel + 1 < n)
          sel++;
        continue;
      }
      if (wch == KEY_RESIZE)
        continue;
      if (wch == KEY_ENTER)
        break;
      continue;
    }
    if (wch == 10 || wch == 13) /* LF/CR */
      break;
    if (wch == 27) { /* Esc */
      sel = -1;
      break;
    }
  }

  curs_set(1);
  layout(t);
  wtimeout(t->input, 80);
  keypad(t->input, TRUE);
  redraw_all(t);
  return sel;
}

/* --- slash commands ------------------------------------------------------- */

static void cmd_help(tui_t *t) {
  push_system_line(t, "");
  push_system_line(t, "Slash commands:");
  push_system_line(t, "  /new, /clear         new session");
  push_system_line(t, "  /session [id]        pick or switch session");
  push_system_line(t, "  /sessions            same as /session");
  push_system_line(t, "  /model [name]        pick or set model");
  push_system_line(t, "  /compact, /summarize compact context");
  push_system_line(t, "  /details             toggle tool body expand");
  push_system_line(t, "  /help                this help");
  push_system_line(t, "  /quit, /q, /exit     quit");
  push_system_line(t, "Keys: Tab/t Thought · Enter send/tool · Ctrl+N newline · ↑↓ hist");
  push_system_line(t, "      Esc cancel · busy Enter queues · perm y/n/a");
  push_system_line(t, "");
}

static int handle_slash(tui_t *t, const char *line, int *should_quit) {
  *should_quit = 0;
  if (!line || line[0] != '/')
    return 0;

  char buf[INPUT_CAP];
  snprintf(buf, sizeof(buf), "%s", line);
  char *cmd = buf + 1;
  while (*cmd == ' ')
    cmd++;
  char *arg = cmd;
  while (*arg && *arg != ' ')
    arg++;
  if (*arg) {
    *arg++ = 0;
    while (*arg == ' ')
      arg++;
  }

  if (strcmp(cmd, "new") == 0 || strcmp(cmd, "clear") == 0) {
    char id[128] = {0};
    if (cst_agent_new_session(t->agent, id, sizeof(id)) != 0) {
      push_system_line(t, "Error: failed to create session");
      set_status(t, "new session failed");
    } else {
      live_end_cleanup(t);
      blocks_clear(&t->hist);
      t->log_scroll = 0;
      t->think_idx = -1;
      print_welcome(t);
      push_system_line(t, "(new session %s — empty)", id[0] ? id : "?");
      status_idle(t);
    }
    return 1;
  }

  if (strcmp(cmd, "session") == 0 || strcmp(cmd, "sessions") == 0) {
    const cst_agent_config_t *cfg = cst_agent_config(t->agent);
    if (!cfg) {
      push_system_line(t, "Error: no agent config");
      return 1;
    }
    if (!arg || !arg[0]) {
      char ids[64][128];
      int n = cst_agent_store_list(cfg->workspace_root, ids, 64);
      if (n <= 0) {
        push_system_line(t, "Sessions: (none)");
        status_idle(t);
        return 1;
      }
      char cur[128] = {0};
      cst_agent_store_get_current(cfg->workspace_root, cur, sizeof(cur));
      int cur_idx = 0;
      for (int i = 0; i < n; i++) {
        if (cur[0] && strcmp(ids[i], cur) == 0) {
          cur_idx = i;
          break;
        }
      }
      int pick = picker_run(t, "Session", ids, n, cur_idx);
      if (pick < 0) {
        set_status(t, "session pick cancelled");
        return 1;
      }
      char chosen[128];
      snprintf(chosen, sizeof(chosen), "%s", ids[pick]);
      if (cst_agent_switch_session(t->agent, chosen) != 0) {
        push_system_line(t, "Error: cannot switch to session '%s'", chosen);
        set_status(t, "switch failed");
      } else {
        reload_hist_from_session(t);
        push_system_line(t, "(switched to %s)", chosen);
        status_idle(t);
      }
      return 1;
    }
    if (cst_agent_switch_session(t->agent, arg) != 0) {
      push_system_line(t, "Error: cannot switch to session '%s'", arg);
      set_status(t, "switch failed");
    } else {
      reload_hist_from_session(t);
      push_system_line(t, "(switched to %s)", arg);
      status_idle(t);
    }
    return 1;
  }

  if (strcmp(cmd, "model") == 0) {
    cst_agent_config_t *mcfg = cst_agent_config_mut(t->agent);
    if (!mcfg) {
      push_system_line(t, "Error: no agent config");
      return 1;
    }
    if (arg && arg[0]) {
      snprintf(mcfg->model, sizeof(mcfg->model), "%s", arg);
      push_system_line(t, "(model → %s)", mcfg->model);
      set_status(t, mcfg->model);
      redraw_all(t);
      return 1;
    }
    char models[32][128];
    int n = cst_models_list(mcfg->model, models, 32);
    if (n <= 0) {
      push_system_line(t, "No models available (set CST_MODELS)");
      return 1;
    }
    int cur_idx = 0;
    for (int i = 0; i < n; i++) {
      if (strcmp(models[i], mcfg->model) == 0) {
        cur_idx = i;
        break;
      }
    }
    int pick = picker_run(t, "Model", models, n, cur_idx);
    if (pick < 0) {
      set_status(t, "model pick cancelled");
      return 1;
    }
    snprintf(mcfg->model, sizeof(mcfg->model), "%s", models[pick]);
    push_system_line(t, "(model → %s)", mcfg->model);
    set_status(t, mcfg->model);
    redraw_all(t);
    return 1;
  }

  if (strcmp(cmd, "compact") == 0 || strcmp(cmd, "summarize") == 0) {
    char err[512] = {0};
    set_status(t, "compacting…");
    redraw_all(t);
    doupdate();
    if (cst_agent_compact(t->agent, err, sizeof(err)) != 0) {
      push_system_line(t, "Error: compact failed: %s", err[0] ? err : "?");
      set_status(t, err[0] ? err : "compact failed");
    } else {
      reload_hist_from_session(t);
      push_system_line(t, "(session compacted)");
      status_idle(t);
    }
    return 1;
  }

  if (strcmp(cmd, "details") == 0) {
    t->details_all = !t->details_all;
    push_system_line(t, "tool details: %s", t->details_all ? "expanded" : "collapsed");
    set_status(t, t->details_all ? "details on" : "details off");
    return 1;
  }

  if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
    cmd_help(t);
    return 1;
  }

  if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "q") == 0 ||
      strcmp(cmd, "exit") == 0) {
    *should_quit = 1;
    return 1;
  }

  push_system_line(t, "Unknown command: /%s  (try /help)", cmd);
  set_status(t, "unknown slash command");
  return 1;
}

static void toggle_think(tui_t *t) {
  int idx = t->focus_think_idx;
  if (idx < 0) {
    for (int i = t->hist.n - 1; i >= 0; i--) {
      if (t->hist.items[i].kind == BLK_THINK) {
        idx = i;
        break;
      }
    }
  }
  if (idx < 0 || idx >= t->hist.n)
    return;
  block_t *b = &t->hist.items[idx];
  if (b->kind != BLK_THINK)
    return;
  b->expanded = !b->expanded;
  /* Keep timed title (Thought · Ns) if already set. */
  if (b->expanded && (!b->title || !b->title[0]))
    block_set_title(b, "Thought");
  t->focus_think_idx = idx;
  draw_log(t);
}

static void toggle_last_tool(tui_t *t) {
  int idx = t->last_tool_idx;
  if (idx < 0 || idx >= t->hist.n) {
    for (int i = t->hist.n - 1; i >= 0; i--) {
      if (t->hist.items[i].kind == BLK_TOOL) {
        idx = i;
        break;
      }
    }
  }
  if (idx < 0 || idx >= t->hist.n)
    return;
  block_t *b = &t->hist.items[idx];
  if (b->kind != BLK_TOOL)
    return;
  b->expanded = !b->expanded;
  t->last_tool_idx = idx;
  draw_log(t);
}

/* --- turn worker ---------------------------------------------------------- */

typedef struct {
  tui_t *t;
  char *prompt;
} turn_arg_t;

static void *turn_thread(void *arg) {
  turn_arg_t *a = arg;
  tui_t *t = a->t;
  cst_agent_hooks_t hooks = {0};
  hooks.on_status = on_status;
  hooks.on_assistant_delta = on_assistant_delta;
  hooks.on_think_delta = on_think_delta;
  hooks.on_tool_event = on_tool_event;
  hooks.on_permission = on_permission;
  hooks.userdata = t;

  char err[512];
  err[0] = 0;
  int rc = cst_agent_run_turn_ex(t->agent, a->prompt, &hooks, err, sizeof(err));

  tui_lock(t);
  t->turn_rc = rc;
  snprintf(t->turn_err, sizeof(t->turn_err), "%s", err);
  collapse_open_think(t);
  if (t->as_live)
    live_seal(t);
  for (int i = 0; i < t->hist.n; i++) {
    if (t->hist.items[i].kind == BLK_TOOL)
      attach_tool_output_from_session(t, &t->hist.items[i]);
  }
  t->turn_done = 1;
  t->busy = 0;
  tui_mark_dirty(t);
  tui_unlock(t);

  free(a->prompt);
  free(a);
  return NULL;
}

static void request_cancel_ui(tui_t *t) {
  cst_agent_request_cancel(t->agent);
  set_status(t, "cancelling…");
  draw_status(t);
}

/* Owns prompt. Returns 0 ok, -1 fail, -2 quit. */
static int start_turn(tui_t *t, char *prompt) {
  if (!prompt)
    return -1;
  if (strcmp(prompt, ":q") == 0 || strcmp(prompt, "quit") == 0 ||
      strcmp(prompt, ":quit") == 0) {
    free(prompt);
    return -2;
  }
  if (prompt[0] == '/') {
    int should_quit = 0;
    handle_slash(t, prompt, &should_quit);
    free(prompt);
    t->log_scroll = 0;
    redraw_all(t);
    return should_quit ? -2 : 0;
  }

  prompt_hist_push(t, prompt);

  block_t *ub = blocks_push(&t->hist);
  if (ub) {
    ub->kind = BLK_USER;
    block_set_title(ub, "You");
    block_set_body(ub, prompt, strlen(prompt));
    ub->expanded = 1;
  }
  t->think_idx = -1;
  t->log_scroll = 0;
  set_status(t, "streaming…");
  redraw_all(t);

  turn_arg_t *ta = calloc(1, sizeof(*ta));
  if (!ta) {
    free(prompt);
    return -1;
  }
  ta->t = t;
  ta->prompt = prompt;
  t->busy = 1;
  t->turn_done = 0;
  pthread_t th;
  if (pthread_create(&th, NULL, turn_thread, ta) != 0) {
    t->busy = 0;
    free(prompt);
    free(ta);
    push_system_line(t, "Error: failed to start turn thread");
    status_idle(t);
    redraw_all(t);
    return -1;
  }
  pthread_detach(th);
  return 0;
}

static int try_start_queued(tui_t *t) {
  if (t->busy || t->queue_n <= 0)
    return 0;
  char *next = queue_pop(t);
  if (!next)
    return 0;
  return start_turn(t, next);
}

static int submit_input(tui_t *t, int busy) {
  if (t->in_len == 0) {
    if (!busy && t->queue_n > 0)
      return try_start_queued(t);
    if (!busy)
      toggle_last_tool(t);
    return 0;
  }

  char *prompt = strdup(t->inbuf);
  t->in_len = 0;
  t->inbuf[0] = 0;
  t->hist_browse = -1;
  layout_maybe_grow_input(t);
  if (!prompt)
    return 0;

  if (busy) {
    if (queue_push(t, prompt) != 0) {
      push_system_line(t, "(queue full — max %d)", QUEUE_CAP);
      set_status(t, "queue full");
      free(prompt);
    } else {
      char msg[64];
      snprintf(msg, sizeof(msg), "queued (%d)", t->queue_n);
      set_status(t, msg);
      free(prompt);
    }
    draw_status(t);
    return 0;
  }
  return start_turn(t, prompt);
}

/* --- main loop ------------------------------------------------------------ */

int cst_tui_run(cst_agent_t *agent) {
  if (!setlocale(LC_ALL, ""))
    setlocale(LC_ALL, "C.UTF-8");

  initscr();
  cbreak();
  noecho();
  keypad(stdscr, TRUE);
  curs_set(1);
  theme_init();

  tui_t t;
  memset(&t, 0, sizeof(t));
  t.agent = agent;
  t.think_idx = -1;
  t.last_tool_idx = -1;
  t.focus_think_idx = -1;
  t.hist_browse = -1;
  pthread_mutex_init(&t.mu, NULL);
  blocks_init(&t.hist);
  if (!t.hist.items) {
    endwin();
    return -1;
  }

  layout(&t);
  reload_hist_from_session(&t);
  status_idle(&t);
  redraw_all(&t);
  wtimeout(t.input, 80);

  for (;;) {
    tui_lock(&t);
    int dirty = t.dirty;
    int turn_done = t.turn_done;
    int turn_rc = t.turn_rc;
    char turn_err[512];
    snprintf(turn_err, sizeof(turn_err), "%s", t.turn_err);
    int perm_ask = t.perm_ask;
    int busy = t.busy;
    t.dirty = 0;
    if (turn_done)
      t.turn_done = 0;
    tui_unlock(&t);

    if (dirty)
      redraw_all(&t);

    if (turn_done) {
      tui_lock(&t);
      if (turn_rc != 0) {
        push_system_line(&t, "Error: %s", turn_err[0] ? turn_err : "?");
        set_status_locked(&t, turn_err[0] ? turn_err : "turn failed");
      } else {
        status_idle(&t);
      }
      t.log_scroll = 0;
      tui_unlock(&t);
      redraw_all(&t);
      if (try_start_queued(&t) == -2)
        break;
      continue;
    }

    if (perm_ask) {
      t.awaiting_perm = 1;
      draw_status(&t);
      wtimeout(t.input, -1);
      for (;;) {
        wint_t wch = 0;
        int rc = wget_wch(t.input, &wch);
        if (rc == ERR)
          continue;
        if (rc == KEY_CODE_YES && wch == KEY_RESIZE) {
          layout(&t);
          wtimeout(t.input, -1);
          redraw_all(&t);
          continue;
        }
        if (wch == L'y' || wch == L'Y') {
          tui_lock(&t);
          t.perm_ans = 1;
          tui_unlock(&t);
          break;
        }
        if (wch == L'n' || wch == L'N') {
          tui_lock(&t);
          t.perm_ans = 0;
          tui_unlock(&t);
          break;
        }
        if (wch == L'a' || wch == L'A') {
          tui_lock(&t);
          perm_set_always(&t, t.perm_tool);
          t.perm_ans = 1;
          tui_unlock(&t);
          break;
        }
      }
      wtimeout(t.input, 80);
      t.awaiting_perm = 0;
      continue;
    }

    wint_t wch = 0;
    int rc = wget_wch(t.input, &wch);
    if (rc == ERR)
      continue;

    if (rc == KEY_CODE_YES) {
      if (wch == KEY_RESIZE) {
        layout(&t);
        wtimeout(t.input, 80);
        redraw_all(&t);
        continue;
      }
      if (wch == KEY_MOUSE) {
        MEVENT ev;
        if (getmouse(&ev) == OK) {
          if (ev.bstate & BUTTON4_PRESSED) {
            t.log_scroll += SCROLL_SPEED;
            draw_log(&t);
          } else if (ev.bstate & BUTTON5_PRESSED) {
            t.log_scroll -= SCROLL_SPEED;
            if (t.log_scroll < 0)
              t.log_scroll = 0;
            draw_log(&t);
          }
        }
        continue;
      }
      if (wch == KEY_PPAGE) {
        t.log_scroll += (t.rows / 2);
        draw_log(&t);
        continue;
      }
      if (wch == KEY_NPAGE) {
        t.log_scroll -= (t.rows / 2);
        if (t.log_scroll < 0)
          t.log_scroll = 0;
        draw_log(&t);
        continue;
      }
      if (wch == KEY_UP) {
        if (t.prompt_hist_n <= 0)
          continue;
        int idx = t.hist_browse;
        if (idx < 0)
          idx = t.prompt_hist_n - 1;
        else if (idx > 0)
          idx--;
        hist_load_into_input(&t, idx);
        layout_maybe_grow_input(&t);
        continue;
      }
      if (wch == KEY_DOWN) {
        if (t.hist_browse < 0)
          continue;
        if (t.hist_browse + 1 >= t.prompt_hist_n) {
          t.in_len = 0;
          t.inbuf[0] = 0;
          t.hist_browse = -1;
        } else {
          hist_load_into_input(&t, t.hist_browse + 1);
        }
        layout_maybe_grow_input(&t);
        continue;
      }
      if (wch == KEY_BACKSPACE) {
        size_t plen = utf8_prev_len(t.inbuf, t.in_len);
        if (plen) {
          t.in_len -= plen;
          t.inbuf[t.in_len] = 0;
          t.hist_browse = -1;
          layout_maybe_grow_input(&t);
        }
        continue;
      }
      /* Enter (keypad) → send */
      if (wch == KEY_ENTER) {
        int st = submit_input(&t, busy);
        if (st == -2)
          break;
        continue;
      }
      continue;
    }

    /* Ctrl+C */
    if (wch == 3) {
      if (busy) {
        request_cancel_ui(&t);
        continue;
      }
      if (t.in_len == 0)
        break;
      t.in_len = 0;
      t.inbuf[0] = 0;
      t.hist_browse = -1;
      layout_maybe_grow_input(&t);
      continue;
    }

    /* Ctrl+U clear line */
    if (wch == 21) {
      t.in_len = 0;
      t.inbuf[0] = 0;
      t.hist_browse = -1;
      layout_maybe_grow_input(&t);
      continue;
    }

    /* Esc */
    if (wch == 27) {
      if (t.awaiting_perm)
        continue;
      if (busy) {
        request_cancel_ui(&t);
        continue;
      }
      if (t.in_len == 0)
        break;
      t.in_len = 0;
      t.inbuf[0] = 0;
      t.hist_browse = -1;
      layout_maybe_grow_input(&t);
      continue;
    }

    /* Send on Enter: KEY_ENTER already handled; CR/LF also send (common).
     * Newline insert: Ctrl+N (14). Ctrl+J==LF usually collides with Enter. */
    if (wch == 10 || wch == 13) {
      int st = submit_input(&t, busy);
      if (st == -2)
        break;
      continue;
    }
    if (wch == 14) {
      input_put_byte(&t, '\n');
      layout_maybe_grow_input(&t);
      continue;
    }

    if ((wch == L'\t' || (!busy && wch == L't')) && t.in_len == 0) {
      toggle_think(&t);
      continue;
    }

    if (wch == 127 || wch == 8) {
      size_t plen = utf8_prev_len(t.inbuf, t.in_len);
      if (plen) {
        t.in_len -= plen;
        t.inbuf[t.in_len] = 0;
        t.hist_browse = -1;
        layout_maybe_grow_input(&t);
      }
      continue;
    }

    if (iswprint(wch) || wcwidth((wchar_t)wch) > 0) {
      input_put_wc(&t, (wchar_t)wch);
      layout_maybe_grow_input(&t);
    }
  }

  if (t.busy) {
    cst_agent_request_cancel(t.agent);
    for (int i = 0; i < 50 && t.busy; i++)
      usleep(100000);
  }

  queue_free_all(&t);
  for (int i = 0; i < t.prompt_hist_n; i++)
    free(t.prompt_hist[i]);

  live_end_cleanup(&t);
  if (t.header)
    delwin(t.header);
  if (t.logw)
    delwin(t.logw);
  if (t.status)
    delwin(t.status);
  if (t.input)
    delwin(t.input);
  blocks_free(&t.hist);
  pthread_mutex_destroy(&t.mu);
  endwin();
  return 0;
}
