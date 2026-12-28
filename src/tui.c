#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_attach.h"
#include "cst_clipboard.h"
#include "cst_keymap.h"
#include "cst_ext.h"
#include "cst_mcp.h"
#include "cst_models.h"
#include "cst_discover.h"
#include "cst_parliament.h"
#include "cst_plugins.h"
#include "cst_realm.h"
#include "cst_provider_switch.h"
#include "cst_skills.h"
#include "cst_subagent.h"
#include "cst_runtime.h"
#include "cst_textsel.h"
#include "cst_perms.h"
#include "cst_sandbox.h"
#include "cst_tools.h"
#include "cst_util.h"
#include "cst_version.h"
#include "os_compat.h"
#include "sashidown.h"
#include "cst_hermit_glyph.h"

#include <locale.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>
#include <ctype.h>
#include <wctype.h>

#ifdef _WIN32
#include <io.h>
#include <unistd.h> /* usleep */
#include <windows.h>
#else
#include <langinfo.h>
#include <strings.h>
#include <unistd.h>
#endif

#include "tui_internal.h"
#include "cst_i18n.h"

int g_nocolor;    /* NO_COLOR */
int g_ascii;      /* non-UTF-8 locale or CST_ASCII=1 */
int g_logo_text;  /* console font lacks the logo's block glyphs */
int g_utf8 = 1;   /* locale can show non-ASCII text */

/* The Windows console (conhost/ConPTY) loses wide characters on insert or
 * delete-character, so curses must repaint cells instead. */
static WINDOW *tui_newwin(int rows, int cols, int y, int x) {
  /* Never create a window extending past the current stdscr bounds: ncurses
   * wnoutrefresh does not clip a window's horizontal origin against newscr,
   * so a window placed past the right edge corrupts/reads past newscr rows. */
  int sr = 0, sc = 0;
  getmaxyx(stdscr, sr, sc);
  if (sr < 1 || sc < 1 || rows < 1 || cols < 1 || y < 0 || x < 0 || y >= sr ||
      x >= sc)
    return NULL;
  if (rows > sr - y)
    rows = sr - y;
  if (cols > sc - x)
    cols = sc - x;
  WINDOW *w = newwin(rows, cols, y, x);
#ifdef _WIN32
  if (w)
    idcok(w, FALSE);
#endif
  return w;
}

#ifdef NCURSES_VERSION
#ifndef _WIN32
int g_kitty_on;
#endif

#ifndef _WIN32
/* Bind the reports and ask whether the terminal speaks the protocol; the
 * flags are pushed once the reply arrives (see tui_wget_wch). */
static void kitty_init(void) {
  char seq[24];
  for (int f = 0; f < 32; f++) {
    snprintf(seq, sizeof(seq), "\033[?%du", f);
    define_key(seq, KEY_KITTY_REPLY);
  }
  for (int cp = 9; cp < KITTY_CP_END; cp++) {
    if (cp != 9 && cp != 13 && cp != 27 && cp < ' ')
      continue;
    if (cp == 27)
      define_key("\033[27u", KEY_KITTY_BASE + cp * 8);
    for (int m = 1; m < 8; m++) {
      snprintf(seq, sizeof(seq), "\033[%d;%du", cp, m + 1);
      define_key(seq, KEY_KITTY_BASE + cp * 8 + m);
    }
  }
  printf("\033[?u");
  fflush(stdout);
}

/* Pop our flags before leaving; harmless if they were never pushed. */
static void kitty_restore(void) {
  if (g_kitty_on) {
    printf("\033[<u");
    fflush(stdout);
    g_kitty_on = 0;
  }
}
#endif /* !_WIN32 */
#endif

/* wget_wch() that turns kitty key reports back into legacy input. */

static int tui_wget_wch(WINDOW *w, wint_t *wch) {
  if (!w) {
    /* Extremely small terminals can leave no room for a window; avoid both
     * NULL dereferences and a tight ERR busy-spin. */
    if (wch)
      *wch = 0;
    napms(50);
    return ERR;
  }
  for (;;) {
    int rc = wget_wch(w, wch);
#if defined(NCURSES_VERSION) && !defined(_WIN32)
    if (rc != KEY_CODE_YES)
      return rc;
    if (*wch == KEY_KITTY_REPLY) {
      if (!g_kitty_on) {
        /* disambiguate: Esc, alt+x, ctrl+x, shift+enter... as CSI u */
        printf("\033[>1u");
        fflush(stdout);
        g_kitty_on = 1;
      }
      continue;
    }
    int k = (int)*wch - KEY_KITTY_BASE;
    if (k < 0 || k >= KITTY_CP_END * 8)
      return rc;
    int out[2];
    int n = cst_key_from_kitty(k / 8, k % 8, out);
    if (n == 0)
      continue;
    if (n == 2)
      unget_wch((wchar_t)out[1]);
    if (out[0] == CST_K_BTAB) {
      *wch = KEY_BTAB;
      return KEY_CODE_YES;
    }
    *wch = (wint_t)out[0];
    return OK;
#else
    return rc;
#endif
  }
}


/* --- theme ---------------------------------------------------------------- */

/* Hermit palette: brand teal, crab orange, eye purple (design mock). */
static void theme_init(void) {
  const char *nc = getenv("NO_COLOR");
  g_nocolor = nc && nc[0];
  const char *asc = hermit_getenv("ASCII");
#if defined(__ANDROID__)
  g_utf8 = 1; /* bionic is UTF-8 only; nl_langinfo needs API 26 */
#elif !defined(_WIN32)
  const char *cs = nl_langinfo(CODESET);
  g_utf8 = cs && (strcasecmp(cs, "UTF-8") == 0 || strcasecmp(cs, "utf8") == 0);
#endif
  g_ascii = asc[0] ? asc[0] != '0' : !g_utf8;
  if (!HAS_COLOR())
    return;
  start_color();
  /* Do NOT call use_default_colors(): -1 would leak the terminal theme. */

  short primary = COLOR_CYAN;
  short panel = COLOR_BLACK;
  short muted = COLOR_WHITE;
  short success = COLOR_GREEN;
  short err = COLOR_RED;
  short assist = COLOR_MAGENTA;
  short text = COLOR_WHITE;
  short box = COLOR_BLACK, side = COLOR_BLACK;
  short accent = COLOR_CYAN, bright = COLOR_WHITE, logo_dim = COLOR_CYAN;
  short tool = COLOR_YELLOW;
  short prompt_c = COLOR_CYAN;

  if (COLORS >= 256) {
    /* Tokyo Night palette: #1a1b26 ground, #7aa2f7 blue accent,
     * #bb9af7 purple thought, #9ece6a green, #e0af68 tool amber. */
    box = 235;
    side = 234;
    accent = 75;
    bright = 255;
    logo_dim = 242;
    primary = 75;
    panel = 233;
    muted = 244;
    success = 114;
    err = 167;
    assist = 177;
    tool = 216;
    prompt_c = 152;
    text = 252;
    if (can_change_color()) {
      init_color(75, 478, 635, 969);   /* #7aa2f7 blue accent */
      init_color(152, 490, 812, 1000); /* #7dcfff prompt cyan */
      init_color(216, 878, 686, 408);  /* #e0af68 tool amber */
      init_color(177, 733, 604, 969);  /* #bb9af7 thought purple */
      init_color(176, 733, 604, 969);  /* #bb9af7 SGR magenta */
      init_color(167, 969, 463, 557);  /* #f7768e error red */
      init_color(168, 878, 686, 408);  /* #e0af68 warm highlight */
      init_color(233, 102, 106, 149);  /* #1a1b26 panel ground */
      init_color(244, 455, 478, 635);  /* #747aa2 readable muted */
      init_color(252, 753, 792, 961);  /* #c0caf5 body text */
      init_color(255, 902, 918, 949);  /* #e6eaf2 bright */
      init_color(114, 620, 808, 416);  /* #9ece6a success green */
      init_color(235, 122, 137, 208);  /* #1f2335 raised box */
      init_color(234, 86, 86, 118);    /* #16161e side rail */
      init_color(242, 255, 282, 408);  /* #414868 logo dim */
    }
  } else if (can_change_color() && COLORS >= 8) {
    init_color(COLOR_BLACK, 102, 106, 149);
    init_color(COLOR_CYAN, 478, 635, 969);
    init_color(COLOR_WHITE, 753, 792, 961);
    init_color(COLOR_GREEN, 620, 808, 416);
    init_color(COLOR_RED, 969, 463, 557);
    init_color(COLOR_MAGENTA, 733, 604, 969);
    init_color(COLOR_YELLOW, 878, 686, 408);
    panel = COLOR_BLACK;
    primary = COLOR_CYAN;
    muted = COLOR_WHITE;
    text = COLOR_WHITE;
    success = COLOR_GREEN;
    err = COLOR_RED;
    assist = COLOR_MAGENTA;
    tool = COLOR_YELLOW;
    prompt_c = COLOR_CYAN;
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
  init_pair(CP_TOOL, tool, panel);
  init_pair(CP_PANEL, text, panel);
  init_pair(CP_SGR_GREEN, success, panel);
  init_pair(CP_SGR_YELLOW, tool, panel);
  init_pair(CP_SGR_CYAN, prompt_c, panel);
  if (COLORS >= 256)
    init_pair(CP_SGR_MAGENTA, 176, panel);
  else
    init_pair(CP_SGR_MAGENTA, COLOR_MAGENTA, panel);

  /* Diff rows: high-contrast xterm-256 palette only.
   * Do NOT init_color() cube indices 16–21 — many terminals ignore it and leave
   * default blues, which made add/del rows unreadable (dark-on-blue). */
  if (COLORS >= 256) {
    init_pair(CP_DIFF_ADD, 114, 22);  /* #9ece6a on #005f00 */
    init_pair(CP_DIFF_DEL, 167, 52);  /* #f7768e on #5f0000 */
    init_pair(CP_DIFF_CTX, 252, panel); /* #c0caf5 on Tokyo Night ground */
  } else {
    init_pair(CP_DIFF_ADD, COLOR_GREEN, COLOR_BLACK);
    init_pair(CP_DIFF_DEL, COLOR_RED, COLOR_BLACK);
    init_pair(CP_DIFF_CTX, COLOR_WHITE, COLOR_BLACK);
  }
  if (COLORS < 256) {
    box = side = panel;
    accent = COLORS >= 8 && !can_change_color() ? COLOR_BLUE : assist;
  }
  init_pair(CP_BOX, text, box);
  init_pair(CP_BOX_MUTED, muted, box);
  init_pair(CP_BOX_ACCENT, accent, box);
  init_pair(CP_BOX_PRIMARY, primary, box);
  init_pair(CP_BOX_BRIGHT, bright, box);
  init_pair(CP_SIDE, text, side);
  init_pair(CP_SIDE_MUTED, muted, side);
  init_pair(CP_SIDE_BRIGHT, bright, side);
  init_pair(CP_SIDE_SUCCESS, success, side);
  init_pair(CP_SIDE_PRIMARY, primary, side);
  init_pair(CP_ACCENT, accent, panel);
  init_pair(CP_BRIGHT, bright, panel);
  init_pair(CP_LOGO_DIM, logo_dim, panel);
  init_pair(CP_SEL, panel, accent);
  /* Same panel ground as the transcript — no raised strip / hairline seam. */
  init_pair(CP_TOPBAR, bright, panel);
  init_pair(CP_TOPBAR_MUTED, muted, panel);
  init_pair(CP_TOPBAR_ACCENT, accent, panel);
}

/* Delete a window without copying it into newscr. On KEY_RESIZE the terminal
 * has already shrunk while old windows still carry their old coordinates; a
 * stale wnoutrefresh both paints dead window content over the freshly painted
 * stdscr and writes past newscr's rows when win->_begx > newscr->_maxx
 * (observed SIGSEGV inside wnoutrefresh after shrinking Konsole). Callers
 * repaint stdscr / the covering region right after dropping a window. */
static void drop_win(WINDOW **w) {
  if (*w)
    delwin(*w);
  *w = NULL;
}

static void theme_paint_root(void) {
  if (!HAS_COLOR())
    return;
  wbkgd(stdscr, COLOR_PAIR(CP_PANEL));
  werase(stdscr);
  wnoutrefresh(stdscr);
}

/* --- start screen ---------------------------------------------------------- */

/* 3-row block font for "HERMIT"; each glyph is 4 columns wide. */
static const char *const LOGO[6][3] = {
    {"█  █", "█▀▀█", "█  █"}, /* H */
    {"█▀▀▀", "█▀▀ ", "▀▀▀▀"}, /* E */
    {"█▀▀█", "█▀▀█", "▀  ▀"}, /* R */
    {"█▀▄█", "█  █", "▀  ▀"}, /* M */
    {"▀█▀▀", " █  ", " ▀▀▀"}, /* I */
    {"▀█▀▀", " █  ", " ▀▀▀"}, /* T */
};
#define LOGO_N 6
#define LOGO_W (LOGO_N * 5 - 1)
#define LOGO_H 3


static void draw_home(tui_t *t) {
  int h, w;
  getmaxyx(t->logw, h, w);
  int box_top = t->in_y - t->log_y;
  int box_bot = box_top + t->in_h;
  int brand_y = box_top - 2;
  if (brand_y < 0)
    brand_y = 0;
  /* Single-line wordmark by default; HERMIT_LOGO=block draws the tall art. */
  int want_block = 0;
  {
    const char *lb = hermit_getenv("LOGO");
    want_block = lb[0] && !strcmp(lb, "block");
  }
  if (want_block && !(g_ascii || !g_utf8 || g_logo_text) &&
      box_top - LOGO_H - 2 >= 0 && w >= LOGO_W) {
    int x0 = (w - LOGO_W) / 2;
    if (x0 < 0)
      x0 = 0;
    int y0 = box_top - LOGO_H - 2;
    for (int g = 0; g < LOGO_N; g++)
      for (int r = 0; r < LOGO_H; r++)
        draw_ansi_at(t->logw, y0 + r, x0 + g * 5, 4, LOGO[g][r],
                     g < 3 ? CP_ACCENT : CP_BRIGHT, 0, 0);
    brand_y = y0 + LOGO_H;
  } else {
    const char *mark = "HERMIT";
    int mw = (int)strlen(mark);
    int x = (w - mw) / 2;
    if (x < 0)
      x = 0;
    if (brand_y >= 1)
      brand_y -= 1;
    draw_ansi_at(t->logw, brand_y, x, 3, "HER", CP_ACCENT, 1, 0);
    draw_ansi_at(t->logw, brand_y, x + 3, mw - 3, "MIT", CP_BRIGHT, 1, 0);
  }
  int ty = brand_y + 1;
  if (ty < box_top) {
    const char *tag = cst_tr(CST_STR_HOME_TAGLINE);
    int tw = vis_cols(tag);
    int x = (w - tw) / 2;
    if (x < 0)
      x = 0;
    draw_ansi_at(t->logw, ty, x, tw > w ? w : tw, tag, CP_MUTED, 0, 0);
  }
  /* Compact parliament chip — never dump full status_text on the home. */
  if (cst_parliament_is_active() && ty + 1 < box_top) {
    cst_parliament_meta_t m;
    memset(&m, 0, sizeof(m));
    cst_parliament_load(&m);
    char sid[64] = {0};
    int sess = cst_parliament_session_ok(sid, sizeof(sid));
    int chair = sess && cst_parliament_is_chair();
    char chip[96];
    snprintf(chip, sizeof(chip), "%s parliament · rev=%lu · %s",
             g_ascii ? "*" : "◆", (unsigned long)m.revision,
             !sess ? "login" : chair ? "chair" : "member");
    int cw = vis_cols(chip);
    if (cw > w - 4)
      cw = w - 4;
    int cx = (w - cw) / 2;
    if (cx < 0)
      cx = 0;
    draw_ansi_at(t->logw, ty + 1, cx, cw, chip, CP_ACCENT, 0, 0);
  }
  int right = t->in_x - t->log_x + t->in_w;
  if (box_bot < h) {
    char hint[128];
    snprintf(hint, sizeof(hint), "%s", cst_tr(CST_STR_HOME_HINT));
    int hw = vis_cols(hint);
    if (right - hw >= 0)
      draw_ansi_at(t->logw, box_bot, right - hw, hw, hint, CP_MUTED, 0, 0);
  }
  if (t->tip && box_bot + 2 < h) {
    char tip[256];
    snprintf(tip, sizeof(tip), "%s  %s", g_ascii ? "*" : "●", t->tip);
    int tw = vis_cols(tip);
    if (tw > w - 4)
      tw = w - 4;
    draw_ansi_at(t->logw, box_bot + 2, (w - tw) / 2, tw, tip, CP_TOOL, 0, 0);
  }
  const char *ext = cst_extensions_report();
  if (ext[0] && box_bot + 3 < h) {
    int ew = vis_cols(ext);
    if (ew > w - 2)
      ew = w - 2;
    draw_ansi_at(t->logw, box_bot + 3, (w - ew) / 2, ew, ext, CP_MUTED, 0, 0);
  }
  int room = h - box_bot;
  draw_completion(t, box_bot, t->in_x - t->log_x, t->in_w, room, 0);
}

/* --- sidebar --------------------------------------------------------------- */

typedef struct {
  char path[200];
  int add, del;
} mod_file_t;

/* Files changed by write tools this session, newest stats merged per path. */
static int collect_modified(const tui_t *t, mod_file_t *out, int max) {
  int n = 0;
  for (int i = 0; i < t->hist.n; i++) {
    const block_t *b = &t->hist.items[i];
    if (b->kind != BLK_TOOL || !cst_tool_is_write(b->tool_name) ||
        strncmp(b->meta, "denied", 6) == 0 || !b->body || !b->body[0])
      continue;
    char path[256];
    diff_extract_path(b->body, b->title, path, sizeof(path));
    if (!path[0])
      continue;
    diff_stats_t st;
    diff_count_stats(b->body, &st);
    int k = 0;
    while (k < n && strcmp(out[k].path, path) != 0)
      k++;
    if (k == n) {
      if (n >= max)
        continue;
      snprintf(out[n].path, sizeof(out[n].path), "%.199s", path);
      out[n].add = out[n].del = 0;
      n++;
    }
    out[k].add += st.additions;
    out[k].del += st.deletions;
  }
  return n;
}

/* Basename of workspace for chrome (folder leaf, not full path). */
static void ws_leaf(const char *ws, char *out, size_t sz) {
  if (!ws || !ws[0] || !sz) {
    if (sz)
      out[0] = 0;
    return;
  }
  const char *slash = strrchr(ws, '/');
  const char *leaf = slash && slash[1] ? slash + 1 : ws;
  if (!leaf[0] && slash > ws) {
    /* trailing slash: step back one segment */
    const char *p = slash;
    while (p > ws && p[-1] != '/')
      p--;
    leaf = p;
  }
  snprintf(out, sz, "%.40s", leaf[0] ? leaf : ws);
}

/* Single-line label fitted to `max_cols` display columns with an ellipsis
 * (never wraps into the next row); newlines/tabs collapse to spaces. */
static void side_fit_label(const char *src, char *out, size_t out_sz,
                           int max_cols) {
  char clean[256];
  size_t o = 0;
  if (src)
    for (const char *p = src; *p && o + 1 < sizeof(clean); p++) {
      if (*p == '\n' || *p == '\r')
        break;
      if (*p == '\t')
        clean[o++] = ' ';
      else
        clean[o++] = *p;
    }
  clean[o] = 0;
  const char *b = clean;
  while (*b == ' ')
    b++;
  size_t blen = strlen(b);
  while (blen > 0 && b[blen - 1] == ' ')
    blen--;
  if (max_cols < 4)
    max_cols = 4;
  size_t fit = utf8_fit_cols(b, blen, max_cols);
  int trunc = blen > fit;
  if (trunc)
    fit = utf8_fit_cols(b, blen, max_cols - 1);
  snprintf(out, out_sz, "%.*s%s", (int)fit, b, trunc ? "…" : "");
}

static int side_is_machine_title(const char *s) {
  if (!s || !s[0])
    return 1;
  return strncasecmp(s, "[session compacted", 18) == 0 ||
         strncasecmp(s, "[compacted", 10) == 0 ||
         strncasecmp(s, "session compacted", 17) == 0;
}

static void side_draw_rule(WINDOW *s, int y, int x, int mw) {
  char rule[80];
  int k = 0;
  int max_chars = mw < 60 ? mw : 60;
  for (int i = 0; i < max_chars && k + 4 < (int)sizeof(rule); i++) {
    memcpy(rule + k, "─", 3);
    k += 3;
  }
  rule[k] = 0;
  draw_ansi_at(s, y, x, mw, rule, CP_SIDE_MUTED, 0, 1);
}

static void draw_side(tui_t *t) {
  if (!t->side)
    return;
  WINDOW *s = t->side;
  if (HAS_COLOR())
    wbkgd(s, COLOR_PAIR(CP_SIDE));
  werase(s);
  int h, w;
  getmaxyx(s, h, w);
  /* Subtle left rail separates the sidebar from the transcript without a
   * heavy border. Content lives in x = 2 .. x + mw. */
  for (int r = 0; r < h; r++)
    draw_ansi_at(s, r, 0, 1, "│", CP_SIDE_MUTED, 0, 1);

  int x = 2, mw = w - 4, y = 0;
  if (mw < 10) {
    x = 1;
    mw = w - 2 > 2 ? w - 2 : 2;
  }
  char line[512];
  /* Bottom block (2 hint rows + rule + version) is anchored at the bottom. */
  int bottom = h - 5;
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);

  /* 1. Workspace + mode summary (topbar already carries HERMIT brand). */
  if (y + 2 < bottom && cfg) {
    char leaf[64];
    ws_leaf(cfg->workspace_root, leaf, sizeof(leaf));
    if (leaf[0]) {
      draw_ansi_at(s, y, x, mw, leaf, CP_SIDE_BRIGHT, 1, 0);
      int lw = utf8_cols(leaf, strlen(leaf));
      char pathp[120];
      side_fit_label(t->where, pathp, sizeof(pathp), mw - lw - 2);
      if (mw - lw - 2 > 4)
        draw_ansi_at(s, y, x + lw + 1, mw - lw - 1, pathp, CP_SIDE_MUTED, 0,
                     1);
      y++;
    }
    int dx = draw_ansi_at(s, y, x, mw,
                          cfg->plan_mode ? cst_tr(CST_STR_PLAN)
                                         : cst_tr(CST_STR_BUILD),
                          CP_SIDE_PRIMARY, 1, 0);
    dx += draw_ansi_at(s, y, x + dx, mw - dx, " · ", CP_SIDE_MUTED, 0, 0);
    dx += draw_ansi_at(s, y, x + dx, mw - dx, cst_mode_name(cfg->mode),
                       CP_SIDE_MUTED, 0, 0);
    int a = approval_mode(t);
    const char *ap = a == CST_APPROVAL_YOLO ? "yolo"
                     : a == CST_APPROVAL_AUTO ? "auto" : "ask";
    dx += draw_ansi_at(s, y, x + dx, mw - dx, " · ", CP_SIDE_MUTED, 0, 0);
    draw_ansi_at(s, y, x + dx, mw - dx, ap,
                 a == CST_APPROVAL_YOLO ? CP_SIDE_PRIMARY : CP_SIDE_MUTED, 0,
                 0);
    y++;
    side_draw_rule(s, y++, x, mw);
  }

  /* 2. Context meter: label + right-aligned %, then thin bar + tokens. */
  if (y + 2 < bottom) {
    draw_ansi_at(s, y, x, mw, cst_tr(CST_STR_CTX), CP_SIDE_MUTED, 0, 0);
    long used;
    int pct = ctx_percent(t, &used);
    char tok[32], pct_s[16];
    fmt_tokens(used, tok, sizeof(tok));
    snprintf(pct_s, sizeof(pct_s), "%d%%", pct);
    int pw = utf8_cols(pct_s, strlen(pct_s));
    draw_ansi_at(s, y, x + mw - pw, pw, pct_s,
                 pct >= 80 ? CP_SIDE_PRIMARY : CP_SIDE_BRIGHT, 0, 0);
    y++;

    char bar[64];
    int tw = utf8_cols(tok, strlen(tok));
    int bw = mw - tw - 2;
    if (bw > 18)
      bw = 18;
    if (bw < 6)
      bw = 6;
    int fill = pct <= 0 ? 0 : pct >= 100 ? bw : (pct * bw) / 100;
    int o = 0;
    for (int i = 0; i < bw && o + 4 < (int)sizeof(bar); i++) {
      const char *g = i < fill ? "━" : "╌";
      memcpy(bar + o, g, strlen(g));
      o += (int)strlen(g);
    }
    bar[o] = 0;
    draw_ansi_at(s, y, x, mw - tw - 1, bar,
                 pct >= 80 ? CP_SIDE_PRIMARY : CP_SIDE_BRIGHT, 0, 0);
    draw_ansi_at(s, y, x + mw - tw, tw, tok, CP_SIDE_MUTED, 0, 0);
    y++;
    side_draw_rule(s, y++, x, mw);
  }

  /* 3. Sessions: filtered titles, `› ` prefix with air, single-line fit. */
  if (y + 3 < bottom && cfg) {
    draw_ansi_at(s, y, x, mw, cst_tr(CST_STR_SESSIONS), CP_SIDE_MUTED, 0, 0);
    const char *ss_hint = "/session";
    int sw = utf8_cols(ss_hint, strlen(ss_hint));
    if (mw > sw + 8)
      draw_ansi_at(s, y, x + mw - sw, sw, ss_hint, CP_SIDE_MUTED, 0, 1);
    y++;

    char ids[8][128];
    int ns = cst_agent_store_list(cfg->workspace_root, ids, 8);
    char cur[128] = {0};
    cst_agent_session_id(t->agent, cur, sizeof(cur));
    int shown = 0, sess_end = bottom - 2;
    for (int i = 0; i < ns && y < sess_end && shown < 4; i++) {
      cst_session_info_t in;
      const char *label = cst_tr(CST_STR_NEW_SESSION);
      if (cst_agent_store_info(cfg->workspace_root, ids[i], &in) == 0) {
        if (!side_is_machine_title(in.title))
          label = in.title;
        else if (!side_is_machine_title(in.first_user))
          label = in.first_user;
      } else {
        continue;
      }
      char fitted[160];
      side_fit_label(label, fitted, sizeof(fitted), mw - 2);
      if (mw < 4)
        break;
      int is_cur = cur[0] && !strcmp(ids[i], cur);
      snprintf(line, sizeof(line), "%s %s",
               is_cur ? (g_ascii ? ">" : "›") : " ", fitted);
      draw_ansi_at(s, y, x, mw, line,
                   cur[0] && !strcmp(ids[i], cur) ? CP_SIDE_BRIGHT : CP_SIDE_MUTED,
                   cur[0] && !strcmp(ids[i], cur), 0);
      y++;
      shown++;
    }
    if (shown == 0 && y < sess_end)
      draw_ansi_at(s, y++, x, mw, cst_tr(CST_STR_EMPTY_SESSIONS),
                   CP_SIDE_MUTED, 0, 1);
    else if (ns > shown && y < sess_end) {
      char more[96];
      cst_trf(CST_STR_MORE_SESSIONS_FMT, more, sizeof(more), ns - shown);
      draw_ansi_at(s, y++, x, mw, more, CP_SIDE_MUTED, 0, 1);
    }
    side_draw_rule(s, y++, x, mw);
  }

  /* 4. Changes: todo progress + modified files with total +adds -dels. */
  if (y + 2 < bottom) {
    mod_file_t mods[16];
    int nm = collect_modified(t, mods, 16);
    int add_sum = 0, del_sum = 0;
    for (int i = 0; i < nm; i++) {
      add_sum += mods[i].add;
      del_sum += mods[i].del;
    }
    draw_ansi_at(s, y, x, mw, cst_tr(CST_STR_CHANGES), CP_SIDE_MUTED, 0, 0);
    if (nm > 0) {
      char sums[40];
      snprintf(sums, sizeof(sums), "+%d -%d", add_sum, del_sum);
      int sw = utf8_cols(sums, strlen(sums));
      draw_ansi_at(s, y, x + mw - sw, sw, sums, CP_SIDE_SUCCESS, 0, 0);
    }
    y++;

    int todo_rows = 0;
    int total = 0;
    if (t->show_todo && t->todo &&
        todo_open_items(t->todo, &total) >= 0 && total > 0) {
      for (const char *p = t->todo; *p && y < bottom - 1 && todo_rows < 2;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= 3) {
          int pair = CP_SIDE_MUTED;
          const char *mark = g_ascii ? "-" : "○";
          if (strncmp(p, "[x]", 3) == 0)
            pair = CP_SIDE_MUTED, mark = g_ascii ? "x" : "✓";
          else if (strncmp(p, "[~]", 3) == 0)
            pair = CP_SIDE_PRIMARY, mark = g_ascii ? "*" : "•";
          const char *txt = p + 3;
          while (txt < p + len && *txt == ' ')
            txt++;
          char raw[200], fit_txt[160];
          snprintf(raw, sizeof(raw), "%.*s", (int)(p + len - txt), txt);
          side_fit_label(raw, fit_txt, sizeof(fit_txt), mw - 2);
          snprintf(line, sizeof(line), "%s %s", mark, fit_txt);
          draw_ansi_at(s, y++, x, mw, line, pair, 0, 0);
          todo_rows++;
        }
        p = nl ? nl + 1 : p + len;
      }
    }
    if (nm > 0 && y < bottom) {
      cst_trf(CST_STR_FILES_MODIFIED_FMT, line, sizeof(line), nm);
      draw_ansi_at(s, y++, x, mw, line, CP_SIDE_MUTED, 0, 0);
    } else if (todo_rows == 0 && y < bottom) {
      draw_ansi_at(s, y++, x, mw, cst_tr(CST_STR_NO_CHANGES), CP_SIDE_MUTED, 0,
                   1);
    }
    side_draw_rule(s, y++, x, mw);
  }

  /* 5. Seat / peers — compact single status row. */
  if (y + 1 < bottom) {
    char sid[64] = {0};
    int sess = cst_parliament_session_ok(sid, sizeof(sid));
    int chair = sess && cst_parliament_is_chair();
    const char *role = !sess ? cst_tr(CST_STR_SIDE_SOLO)
                       : chair ? cst_tr(CST_STR_SIDE_CHAIR)
                               : cst_tr(CST_STR_SIDE_MEMBER);
    int pair = !sess ? CP_SIDE_MUTED
                     : chair ? CP_SIDE_SUCCESS : CP_SIDE_PRIMARY;
    draw_ansi_at(s, y, x, mw, cst_tr(CST_STR_SEAT), CP_SIDE_MUTED, 0, 0);
    char rline[96];
    snprintf(rline, sizeof(rline), "%s %s",
             g_ascii ? "*" : "●", role);
    int rw = utf8_cols(rline, strlen(rline));
    draw_ansi_at(s, y, x + mw - rw, rw, rline, pair, 0, 0);
    y++;
    if (cst_parliament_is_active() && y < bottom) {
      int pid = 0, port = 0;
      char diid[64] = {0};
      int svc =
          cst_parliament_daemon_info(&pid, diid, sizeof(diid), &port) == 0;
      if (!svc) {
        draw_ansi_at(s, y++, x, mw, cst_tr(CST_STR_SIDE_OFFLINE),
                     CP_SIDE_MUTED, 0, 1);
      } else {
        cst_peer_info_t peers[8];
        int np = cst_discover_local_list(NULL, peers, 8);
        {
          char peers[128];
          if (g_ascii || cst_i18n_active() != CST_LANG_ZH)
            snprintf(peers, sizeof(peers), cst_tr(CST_STR_SIDE_PEERS_FMT),
                     port, np, np == 1 ? "" : "s");
          else
            snprintf(peers, sizeof(peers), cst_tr(CST_STR_SIDE_PEERS_FMT),
                     port, np);
          draw_ansi_at(s, y++, x, mw, peers, CP_SIDE_MUTED, 0, 0);
        }
      }
    }
  }

  /* Bottom key hints in two aligned columns + version. */
  if (h >= 6) {
    int colw = mw / 2;
    struct { const char *k1, *k2; cst_str_t l1, l2; } rows[2] = {
        {"Tab", "Enter", CST_STR_K_MODE, CST_STR_K_EXPAND},
        {"^P", "/lang", CST_STR_K_CMDS, CST_STR_K_LANG},
    };
    for (int r = 0; r < 2; r++) {
      int ry = h - 4 + r;
      draw_ansi_at(s, ry, x, 4, rows[r].k1, CP_SIDE_BRIGHT, 0, 0);
      draw_ansi_at(s, ry, x + 4, colw - 4, cst_tr(rows[r].l1),
                   CP_SIDE_MUTED, 0, 0);
      draw_ansi_at(s, ry, x + colw, 6, rows[r].k2, CP_SIDE_BRIGHT, 0, 0);
      draw_ansi_at(s, ry, x + colw + 6, mw - colw - 6, cst_tr(rows[r].l2),
                   CP_SIDE_MUTED, 0, 0);
    }
    draw_ansi_at(s, h - 1, x, mw, "Hermit " CST_VERSION, CP_SIDE_MUTED, 0, 1);
  }
  wnoutrefresh(s);
}

/* Ordered selection [y1:x1, y2:x2] over display lines, snapped to words or
 * whole lines by the click count; x2 < 0 means the end of the line. */
static void sel_range(const tui_t *t, const dlines_t *dl, int *y1, int *x1,
                      int *y2, int *x2) {
  int ay = t->sel_ay, ax = t->sel_ax, by = t->sel_y, bx = t->sel_x;
  if (by < ay || (by == ay && bx < ax)) {
    int ty = ay, tx = ax;
    ay = by, ax = bx, by = ty, bx = tx;
  }
  if (t->sel_mode == 2) {
    int c1, c2;
    if (ay >= 0 && ay < dl->n) {
      cst_textsel_word(dl->lines[ay].text, dl->lines[ay].indent, ax, &c1, &c2);
      ax = c1;
    }
    if (by >= 0 && by < dl->n) {
      cst_textsel_word(dl->lines[by].text, dl->lines[by].indent, bx, &c1, &c2);
      bx = c2;
    }
  } else if (t->sel_mode == 3) {
    while (ay > 0 && ay < dl->n && dl->lines[ay].cont)
      ay--;
    while (by + 1 < dl->n && dl->lines[by + 1].cont)
      by++;
    ax = 0;
    bx = -1;
  }
  *y1 = ay, *x1 = ax, *y2 = by, *x2 = bx;
}

static void draw_selection(tui_t *t, const dlines_t *dl, int h, int w) {
  if (t->sel_state != SEL_DRAG && t->sel_state != SEL_SHOWN)
    return;
  int y1, x1, y2, x2;
  sel_range(t, dl, &y1, &x1, &y2, &x2);
  for (int row = 0; row < h; row++) {
    int li = t->log_start + row;
    if (li < y1 || li > y2)
      continue;
    int a = li == y1 ? x1 : 0;
    int b = li == y2 && x2 >= 0 ? x2 : w - 1;
    if (li < dl->n)
      cst_textsel_snap(dl->lines[li].text, dl->lines[li].indent, &a, &b);
    if (a < 0)
      a = 0;
    if (b >= w)
      b = w - 1;
    if (a <= b)
      mvwchgat(t->logw, row, a, b - a + 1, A_REVERSE,
               HAS_COLOR() ? CP_PANEL : 0, NULL);
  }
}

/* True when the log window row still shows a non-blank glyph. Fingerprint
 * skips assume the curses buffer matches the last paint; a root erase or a
 * failed wide-char refresh can blank the row while the fingerprint stays. */
static int log_row_has_glyph(WINDOW *w, int row, int cols) {
  if (!w || row < 0 || cols < 1)
    return 0;
  for (int x = 0; x < cols; x++) {
    chtype ch = mvwinch(w, row, x) & A_CHARTEXT;
    if (ch != ' ' && ch != 0)
      return 1;
  }
  return 0;
}

static int dline_visible(const dline_t *L) {
  if (!L)
    return 0;
  if (L->bar || L->fill)
    return 1;
  if (!L->text)
    return 0;
  for (const unsigned char *p = (const unsigned char *)L->text; *p; p++)
    if (*p > ' ')
      return 1;
  return 0;
}

/* Content fingerprint for one display line (D5 incremental paint). */
static unsigned long dline_fp(const dline_t *L) {
  unsigned long h = 2166136261u;
  if (!L)
    return 0;
  const unsigned char *p = (const unsigned char *)(L->text ? L->text : "");
  for (; *p; p++)
    h = (h ^ *p) * 16777619u;
  h ^= (unsigned long)L->pair * 131u;
  h ^= (unsigned long)L->bold << 1;
  h ^= (unsigned long)L->dim << 2;
  h ^= (unsigned long)L->indent << 3;
  h ^= (unsigned long)L->fill << 8;
  h ^= (unsigned long)L->bar << 16;
  return h ? h : 1u;
}

static void draw_log(tui_t *t) {
  if (!t->logw)
    return;
  if (HAS_COLOR())
    wbkgd(t->logw, COLOR_PAIR(CP_PANEL));
  int h, w;
  getmaxyx(t->logw, h, w);
  if (h < 1 || w < 1)
    return;

  /* Selection / completion overlay the window; resize invalidates fingerprints. */
  int force = t->paint_force || t->home || h != t->paint_h || w != t->paint_w ||
              t->sel_state == SEL_DRAG || t->sel_state == SEL_SHOWN ||
              t->comp_n > 0 || t->comp_drawn > 0;
  if (force) {
    werase(t->logw);
    t->paint_force = 0;
  }

  if (t->home) {
    draw_home(t);
    t->paint_h = h;
    t->paint_w = w;
    if (t->paint_fp && t->paint_fp_cap > 0)
      memset(t->paint_fp, 0, (size_t)t->paint_fp_cap * sizeof(unsigned long));
    /* redraw_all erases stdscr first; untouched rows would stay blank. */
    touchwin(t->logw);
    wnoutrefresh(t->logw);
    if (t->input) {
      touchwin(t->input);
      wnoutrefresh(t->input);
    }
    return;
  }

  build_display(t, &t->disp_dl, w);
  dlines_t *dl = &t->disp_dl;
  int total = dl->n > 0 ? dl->n : 1;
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
  t->log_start = start;

  if (t->row_blk_cap < h) {
    int *nb = realloc(t->row_blk, (size_t)h * sizeof(int));
    if (nb) {
      t->row_blk = nb;
      t->row_blk_cap = h;
    }
  }
  if (t->paint_fp_cap < h) {
    unsigned long *nf =
        realloc(t->paint_fp, (size_t)h * sizeof(unsigned long));
    if (nf) {
      for (int i = t->paint_fp_cap; i < h; i++)
        nf[i] = 0;
      t->paint_fp = nf;
      t->paint_fp_cap = h;
    }
  }

  int more_on = t->log_scroll > 0 && h > 2;
  char more[64];
  int more_w = 0;
  if (more_on) {
    snprintf(more, sizeof(more), g_ascii ? " v%d" : " ↓%d", t->log_scroll);
    more_w = utf8_cols(more, strlen(more));
  }

  for (int row = 0; row < h; row++) {
    int li = start + row;
    if (row < t->row_blk_cap)
      t->row_blk[row] = li >= 0 && li < dl->n ? dl->lines[li].blk : -1;
    unsigned long fp = 0;
    dline_t *L = NULL;
    if (li >= 0 && li < dl->n) {
      L = &dl->lines[li];
      fp = dline_fp(L);
    }
    if (more_on && row == h - 1)
      fp ^= (unsigned long)t->log_scroll * 0x9e3779b9u + 0x100u;
    if (!force && t->paint_fp && row < t->paint_fp_cap &&
        t->paint_fp[row] == fp) {
      /* Keep the skip only while the row still has the glyphs we painted. */
      if (!(dline_visible(L) && !log_row_has_glyph(t->logw, row, w)))
        continue;
    }
    wmove(t->logw, row, 0);
    wclrtoeol(t->logw);
    if (L) {
      if (L->fill && HAS_COLOR()) {
        wattrset(t->logw, COLOR_PAIR(L->fill));
        mvwhline(t->logw, row, 0, ' ', w);
        wattrset(t->logw, A_NORMAL);
      }
      draw_ansi_at(t->logw, row, L->indent, w - L->indent, L->text, L->pair,
                   L->bold, L->dim);
      if (L->bar)
        put_wc(t->logw, row, 0, L'┃',
               HAS_COLOR() ? (int)COLOR_PAIR(L->bar) : 0);
    }
    if (t->paint_fp && row < t->paint_fp_cap)
      t->paint_fp[row] = fp;
  }
  draw_selection(t, dl, h, w);
  if (more_on) {
    int mx = w - more_w - 1 > 0 ? w - more_w - 1 : 0;
    draw_ansi_at(t->logw, h - 1, mx, more_w, more, CP_MUTED, 0, 0);
  }
  draw_completion(t, h - 1, 0, w < 90 ? w : 90, h - 1, 1);
  t->paint_h = h;
  t->paint_w = w;
  /* redraw_all() clears stdscr before this refresh. Fingerprint skips leave
   * rows untouched, and wnoutrefresh would then copy nothing back — the
   * transcript vanishes until a resize forces a full paint. */
  touchwin(t->logw);
  wnoutrefresh(t->logw);
}

static int is_home(const tui_t *t) {
  return t->hist.n == 0 && !t->as_live && !t->busy;
}

static void layout(tui_t *t);

static void draw_topbar(tui_t *t) {
  if (!t->header)
    return;
  WINDOW *w = t->header;
  if (HAS_COLOR())
    wbkgd(w, COLOR_PAIR(CP_TOPBAR));
  werase(w);
  int bw = getmaxx(w);
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  char left[256];
  const char *title = t->title[0] ? t->title : cst_tr(CST_STR_NEW_SESSION);
  /* Session store ids look like hex prefixes — keep chrome human. */
  {
    int hexish = 1;
    size_t n = strlen(title);
    if (n >= 8 && n <= 40) {
      for (size_t i = 0; i < n; i++) {
        char c = title[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F') || c == '-')) {
          hexish = 0;
          break;
        }
      }
    } else {
      hexish = 0;
    }
    if (hexish)
      title = cst_tr(CST_STR_NEW_SESSION);
  }
  /* HERMIT · workspace · title | Plan · mode · model */
  int x = 1;
  x += draw_ansi_at(w, 0, x, 6, "HERMIT", CP_TOPBAR_ACCENT, 1, 0);
  x += draw_ansi_at(w, 0, x, 1, " ", CP_TOPBAR_MUTED, 0, 0);

  char leaf[48] = "";
  if (cfg)
    ws_leaf(cfg->workspace_root, leaf, sizeof(leaf));
  char mid[160] = "";
  int right_room = 0;
  if (cfg) {
    const char *plan = cfg->plan_mode ? "Plan" : "Build";
    const char *mode = cst_mode_name(cfg->mode);
    snprintf(mid, sizeof(mid), "%s · %s · %.28s", plan, mode, cfg->model);
    right_room = utf8_cols(mid, strlen(mid)) + 2;
  }
  if (leaf[0]) {
    int lmax = bw - x - 1 - right_room - 12;
    if (lmax < 6)
      lmax = 6;
    size_t lfit = utf8_fit_cols(leaf, strlen(leaf), lmax);
    snprintf(left, sizeof(left), "%.*s", (int)lfit, leaf);
    x += draw_ansi_at(w, 0, x, bw - x, left, CP_TOPBAR_MUTED, 0, 0);
    x += draw_ansi_at(w, 0, x, 3, g_ascii ? " / " : " · ", CP_TOPBAR_MUTED, 0,
                      0);
  }
  int title_max = bw - x - 1 - right_room;
  if (title_max < 8)
    title_max = 8;
  size_t tfit = utf8_fit_cols(title, strlen(title), title_max);
  snprintf(left, sizeof(left), "%.*s", (int)tfit, title);
  x += draw_ansi_at(w, 0, x, bw - x, left, CP_TOPBAR, 1, 0);
  int right = bw - 1;
  if (mid[0] && x + 2 < right) {
    int mw = utf8_cols(mid, strlen(mid));
    int mx = right - mw;
    if (mx < x + 2)
      mx = x + 2;
    draw_ansi_at(w, 0, mx, right - mx + 1, mid, CP_TOPBAR_MUTED, 0, 0);
  }
  wnoutrefresh(w);
}

/* Frame coalescing: the draw_* painters above only stage into the virtual
 * screen (wnoutrefresh); doupdate() here pushes one combined frame to the
 * terminal. Every draw_* name keeps its old "paint now" contract through the
 * wrappers below, so existing call sites need no changes and no extra
 * refreshes: one frame = one doupdate instead of one per window. */
/* The turn worker appends to the transcript and rewrites its wrapped-line
 * caches from another thread, so every draw holds the TUI lock: `hist` may be
 * reallocated under a frame otherwise, and a card head could be drawn from one
 * revision beside a body from the next. The mutex is recursive, so a modal or
 * a slash command that already holds it still redraws. */
void draw_topbar_f(tui_t *t) {
  tui_lock(t);
  draw_topbar(t);
  tui_unlock(t);
  doupdate();
}
void draw_log_f(tui_t *t) {
  tui_lock(t);
  draw_log(t);
  tui_unlock(t);
  doupdate();
}
static void draw_side_f(tui_t *t) {
  tui_lock(t);
  draw_side(t);
  tui_unlock(t);
  doupdate();
}
void draw_status_f(tui_t *t) {
  tui_lock(t);
  draw_status(t);
  tui_unlock(t);
  doupdate();
}
static void draw_input_f(tui_t *t) {
  tui_lock(t);
  draw_input(t);
  tui_unlock(t);
  doupdate();
}

static void draw_ask_pane(tui_t *t) {
  if (!t->ask_log)
    return;
  /* Caller must hold t->mu (redraw_all / draw_ask_pane_f). Snapshot the
   * streaming buffers so a delta realloc cannot free under mvwaddnstr. */
  cst_buf_t view = {0};
  if (t->ask_hist.buf && t->ask_hist.len)
    cst_buf_append(&view, t->ask_hist.buf, t->ask_hist.len);
  if (t->ask_live.buf && t->ask_live.len) {
    if (view.len)
      cst_buf_puts(&view, "\n");
    cst_buf_append(&view, t->ask_live.buf, t->ask_live.len);
  }
  int side_busy = cst_side_ask_busy(t->side_ask);
  int side_focus = t->side_focus;
  size_t in_len = t->ask_in_len;
  size_t in_cur = t->ask_cur;
  char inbuf[sizeof(t->ask_inbuf)];
  memcpy(inbuf, t->ask_inbuf, sizeof(inbuf));

  werase(t->ask_log);
  int h = 0, w = 0;
  getmaxyx(t->ask_log, h, w);
  if (h < 1 || w < 4) {
    cst_buf_free(&view);
    return;
  }
  const char *title = side_focus ? "[side-ask FOCUSED]" : "[side-ask]";
  if (HAS_COLOR())
    wattron(t->ask_log, COLOR_PAIR(CP_PRIMARY) | A_BOLD);
  mvwaddnstr(t->ask_log, 0, 0, title, w);
  if (HAS_COLOR())
    wattroff(t->ask_log, COLOR_PAIR(CP_PRIMARY) | A_BOLD);
  const char *s =
      view.buf ? view.buf : "(read-only fork; /side-ask ask; Tab focus)";
  int row = 1;
  while (s && *s && row < h) {
    /* Fit by display columns, not raw bytes — UTF-8 mid-char cuts confuse
     * ncurses wide-char accounting and can leave negative lastchar. */
    size_t n = utf8_fit_cols(s, strcspn(s, "\n"), w > 0 ? w : 1);
    mvwaddnstr(t->ask_log, row, 0, s, (int)n);
    row++;
    if (s[n] == '\n')
      s += n + 1;
    else if (s[n])
      s += n;
    else
      break;
  }
  if (side_busy && row < h) {
    if (HAS_COLOR())
      wattron(t->ask_log, COLOR_PAIR(CP_MUTED));
    mvwaddnstr(t->ask_log, row, 0, "...", w);
    if (HAS_COLOR())
      wattroff(t->ask_log, COLOR_PAIR(CP_MUTED));
  }
  cst_buf_free(&view);
  wnoutrefresh(t->ask_log);

  if (!t->ask_input)
    return;
  werase(t->ask_input);
  getmaxyx(t->ask_input, h, w);
  box(t->ask_input, 0, 0);
  const char *prompt = side_focus ? "> " : "  ";
  int px = 1 + (int)strlen(prompt);
  int room = w - px - 1;
  if (room < 1)
    room = 1;
  mvwaddnstr(t->ask_input, 1, 1, prompt, w - 2);
  if (in_len > 0) {
    size_t fit = utf8_fit_cols(inbuf, in_len, room);
    mvwaddnstr(t->ask_input, 1, px, inbuf, (int)fit);
  }
  if (side_focus) {
    int cx = px + (int)utf8_cols(inbuf, in_cur);
    if (cx >= w - 1)
      cx = w - 2;
    if (cx < 1)
      cx = 1;
    wmove(t->ask_input, 1, cx);
  }
  wnoutrefresh(t->ask_input);
}

static void draw_ask_pane_f(tui_t *t) {
  tui_lock(t);
  draw_ask_pane(t);
  tui_unlock(t);
  doupdate();
}

void redraw_all(tui_t *t) {
  tui_lock(t);
  /* Layout re-measures the transcript, so it belongs under the same lock. */
  if (is_home(t) != t->home)
    layout(t);
  theme_paint_root();
  draw_topbar(t);
  draw_log(t);
  draw_todo(t);
  draw_side(t);
  draw_ask_pane(t);
  draw_status(t);
  draw_input(t);
  tui_unlock(t);
  doupdate();
}

/* --- session reload ------------------------------------------------------- */

void push_system_line(tui_t *t, const char *fmt, ...);

/* Push finished background jobs into the transcript (non-modal). */
static int drain_job_completions(tui_t *t) {
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  if (!cfg || !cfg->runtime)
    return 0;
  cst_job_completion_t comps[8];
  int n = cst_runtime_take_ui_completions(cfg->runtime, comps, 8);
  for (int i = 0; i < n; i++) {
    /* Compact collapsible card instead of a long "job id status exit=..."
     * line that duplicates the exit code and spills raw output across the
     * screen. Expanded body strips "exit=N " and restores newlines. */
    char clean[512];
    job_summary_clean(clean, sizeof(clean), comps[i].summary);
    tui_lock(t);
    block_t *b = blocks_push(&t->hist);
    if (b) {
      b->kind = BLK_JOB;
      block_set_title(b, comps[i].id);
      snprintf(b->meta, sizeof(b->meta), "%s|%d|%ld", comps[i].status,
               comps[i].exit_code, comps[i].ms);
      block_set_body(b, clean, strlen(clean));
      b->finished = 1;
      b->expanded = 0;
    }
    tui_unlock(t);
  }
  if (n > 0)
    t->jobs_done += n;
  return n;
}

void push_system_line(tui_t *t, const char *fmt, ...) {
  char tmp[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  /* Recursive mu: worker deltas and draw_* may already hold it. Unlocked
   * push races blocks_push realloc against on_think_delta / on_tool_event. */
  tui_lock(t);
  block_t *b = blocks_push(&t->hist);
  if (b) {
    b->kind = BLK_SYSTEM;
    block_set_body(b, tmp, strlen(tmp));
  }
  tui_unlock(t);
}

typedef struct {
  char id[CTL_MAX_ID];
  char title[160];
} call_title_t;

/* Native tool_calls JSON → per-call one-line titles for replayed cards. */
static void remember_call_titles(const char *json, call_title_t *v, int *n) {
  cJSON *arr = cJSON_Parse(json);
  const cJSON *it;
  cJSON_ArrayForEach(it, arr) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
    const cJSON *fn = cJSON_GetObjectItemCaseSensitive(it, "function");
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(fn, "name");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(fn, "arguments");
    if (!cJSON_IsString(id) || !cJSON_IsString(name))
      continue;
    ctl_tool_call_t c;
    memset(&c, 0, sizeof(c));
    if (cst_tool_call_from_native(&c, id->valuestring, name->valuestring,
                                  cJSON_IsString(args) ? args->valuestring
                                                       : "{}") == 0) {
      int k = *n < 64 ? (*n)++ : 63;
      snprintf(v[k].id, sizeof(v[k].id), "%s", id->valuestring);
      tool_arg_summary(&c, v[k].title, sizeof(v[k].title));
    }
    for (int i = 0; i < c.nargs; i++)
      free(c.args[i].value);
  }
  cJSON_Delete(arr);
}

void reload_hist_from_session(tui_t *t) {
  tui_lock(t);
  live_end_cleanup(t);
  blocks_clear(&t->hist);
  t->log_scroll = 0;
  t->think_idx = -1;
  t->last_tool_idx = -1;
  t->focus_think_idx = -1;

  cst_session_t *s = cst_agent_session(t->agent);
  if (!s) {
    tui_unlock(t);
    return;
  }
  cst_session_lock(s);
  int n = cst_session_count(s);
  int non_sys = 0;
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (m && m->role != CST_ROLE_SYSTEM)
      non_sys++;
  }
  int skip = non_sys > REPLAY_MSGS ? non_sys - REPLAY_MSGS : 0;
  int seen = 0;
  static call_title_t titles[64];
  int ntitles = 0;
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (!m || m->role == CST_ROLE_SYSTEM)
      continue;
    if (seen++ < skip)
      continue;
    if (m->role == CST_ROLE_ASSISTANT && m->tool_calls_json)
      remember_call_titles(m->tool_calls_json, titles, &ntitles);
    if (m->role == CST_ROLE_ASSISTANT &&
        (!m->content || !m->content[strspn(m->content, " \t\r\n")]))
      continue; /* tool calls only */
    block_t *b = blocks_push(&t->hist);
    if (!b)
      continue;
    if (msg_is_tool_result(m)) {
      b->kind = BLK_TOOL;
      snprintf(b->tool_name, sizeof(b->tool_name), "%s",
               m->tool_name[0] ? m->tool_name : "tool");
      snprintf(b->tool_id, sizeof(b->tool_id), "%s", m->tool_call_id);
      snprintf(b->meta, sizeof(b->meta), "done");
      const char *body;
      size_t blen;
      tool_result_view(m->content, &body, &blen);
      block_set_body(b, body, blen);
      {
        char path[256];
        diff_extract_path(b->body, NULL, path, sizeof(path));
        const char *title = path;
        for (int k = 0; !path[0] && k < ntitles; k++)
          if (strcmp(titles[k].id, m->tool_call_id) == 0)
            title = titles[k].title;
        block_set_title(b, title);
      }
      /* OpenCode: write/edit cards open (still fold at DIFF_FOLD_LINES). */
      if (cst_tool_is_write(b->tool_name))
        b->expanded = 1;
      else
        b->expanded = 0;
      /* Replayed history: no live event will ever address this card again. */
      b->finished = 1;
      t->last_tool_idx = t->hist.n - 1;
    } else if (cst_message_is_note(m)) {
      b->kind = BLK_SYSTEM;
      const char *c = m->content ? m->content : "";
      const char *nl = strchr(c, '\n');
      block_set_body(b, c, nl ? (size_t)(nl - c) : strlen(c));
    } else if (m->role == CST_ROLE_USER) {
      b->kind = BLK_USER;
      block_set_title(b, "You");
      cst_buf_t ub = {0};
      cst_buf_puts(&ub, m->content ? m->content : "");
      for (int k = 0; k < m->nattach; k++) {
        char d[128];
        cst_attach_describe(&m->attach[k], d, sizeof(d));
        cst_buf_printf(&ub, "\n[%s %s · %s]",
                       cst_attach_is_image(&m->attach[k]) ? "image"
                                                          : "document",
                       m->attach[k].name, d);
      }
      block_set_body(b, ub.buf ? ub.buf : "", ub.len);
      cst_buf_free(&ub);
      b->expanded = 1;
    } else if (m->role == CST_ROLE_ASSISTANT) {
      b->kind = BLK_ASSISTANT;
      block_set_title(b, "Assistant");
      if (m->content)
        block_set_body(b, m->content, strlen(m->content));
      b->expanded = 1;
      block_render_assistant(b);
    }
  }
  cst_session_unlock(s);
  tui_unlock(t);
}

/* --- layout --------------------------------------------------------------- */

static int input_visual_rows(const tui_t *t) {
  int cr, cc;
  int rows = input_layout(t, NULL, NULL, &cr, &cc);
  if (rows < 1)
    rows = 1;
  if (rows > INPUT_MAX_ROWS)
    rows = INPUT_MAX_ROWS;
  return rows;
}

#ifdef _WIN32
static DWORD g_con_in_mode;
static int g_con_in_saved;

/* QuickEdit makes the console select text itself and swallow the clicks;
 * it is off while the TUI owns the mouse and restored on exit. */
static void win_console_mouse(int on) {
  HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
  DWORD m;
  if (!GetConsoleMode(h, &m))
    return;
  if (!g_con_in_saved) {
    g_con_in_mode = m;
    g_con_in_saved = 1;
  }
  if (on)
    m = (m & ~(DWORD)ENABLE_QUICK_EDIT_MODE) | ENABLE_MOUSE_INPUT |
        ENABLE_EXTENDED_FLAGS;
  else
    m = g_con_in_mode | ENABLE_EXTENDED_FLAGS;
  SetConsoleMode(h, m);
}

static CONSOLE_FONT_INFOEX g_con_font;
static int g_con_font_saved;

/* conhost has no glyph fallback: NSimSun, the default on Chinese systems,
 * draws U+2580 as an empty box. */
static int win_font_has(const WCHAR *face, WCHAR ch) {
  HDC dc = CreateCompatibleDC(NULL);
  if (!dc)
    return 1;
  HFONT font = CreateFontW(16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                           0, 0, 0, FF_MODERN, face);
  WORD idx = 0;
  int ok = 1;
  if (font) {
    HGDIOBJ old = SelectObject(dc, font);
    if (GetGlyphIndicesW(dc, &ch, 1, &idx, GGI_MARK_NONEXISTING_GLYPHS) == 1)
      ok = idx != 0xffff;
    SelectObject(dc, old);
    DeleteObject(font);
  }
  DeleteDC(dc);
  return ok;
}

/* Raster fonts cannot draw UTF-8 box drawing or CJK; switch the console to
 * a TrueType font of the same height while the TUI runs. */
static void win_console_font(int on) {
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  if (!on) {
    if (g_con_font_saved)
      SetCurrentConsoleFontEx(h, FALSE, &g_con_font);
    g_con_font_saved = 0;
    return;
  }
  CONSOLE_FONT_INFOEX f = {.cbSize = sizeof f};
  if (!GetCurrentConsoleFontEx(h, FALSE, &f))
    return;
  if (!(f.FontFamily & TMPF_TRUETYPE)) {
    g_con_font = f;
    CONSOLE_FONT_INFOEX tt = {.cbSize = sizeof tt};
    tt.dwFontSize.Y = f.dwFontSize.Y > 0 ? f.dwFontSize.Y : 16;
    tt.FontFamily = FF_MODERN | TMPF_TRUETYPE;
    tt.FontWeight = FW_NORMAL;
    wcscpy(tt.FaceName, GetACP() == 936 ? L"NSimSun" : L"Consolas");
    if (!SetCurrentConsoleFontEx(h, FALSE, &tt))
      return;
    g_con_font_saved = 1;
    f = tt;
  }
  if (!getenv("WT_SESSION") && !win_font_has(f.FaceName, 0x2580))
    g_logo_text = 1;
}
#endif

#define MOUSE_RUN_MAX 16
/* getmouse() hands out a run of queued events newest first (the Windows
 * console driver queues press, motion and release together); returns them
 * oldest first. */
static int get_mouse_run(MEVENT *out, int max) {
  int n = 0;
  while (n < max && getmouse(&out[n]) == OK)
    n++;
  for (int i = 0; i < n / 2; i++) {
    MEVENT tmp = out[i];
    out[i] = out[n - 1 - i];
    out[n - 1 - i] = tmp;
  }
  return n;
}

void apply_mouse(const tui_t *t) {
  mousemask(t->mouse_on ? (mmask_t)(ALL_MOUSE_EVENTS | REPORT_MOUSE_POSITION)
                        : 0,
            NULL);
  mouseinterval(0);
#ifdef _WIN32
  win_console_mouse(t->mouse_on);
#elif defined(NCURSES_VERSION)
  /* ncurses only asks for presses and releases (1000). 1002 also reports
   * motion while a button is held, for drag selection; terminals treat it as
   * replacing 1000, so it goes after mousemask and is turned off explicitly. */
  printf(t->mouse_on ? "\033[?1002h" : "\033[?1002l");
  fflush(stdout);
#endif
}

static void free_windows(tui_t *t) {
  WINDOW **ws[] = {&t->header,   &t->logw,     &t->status, &t->input,
                   &t->todow,    &t->side,     &t->ask_log, &t->ask_input};
  for (size_t i = 0; i < sizeof(ws) / sizeof(ws[0]); i++)
    drop_win(ws[i]);
}

static int clampi(int v, int lo, int hi) {
  return v < lo ? lo : v > hi ? hi : v;
}

static void draw_topbar(tui_t *t);

/* Start screen: centered brand + composer. Session: top chrome, transcript,
 * input card, status; optional sidebar. */
static void layout(tui_t *t) {
  getmaxyx(stdscr, t->rows, t->cols);
  if (t->rows < 4)
    t->rows = 4;
  if (t->cols < 20)
    t->cols = 20;
  free_windows(t);
  theme_paint_root();
  /* Windows were recreated — fingerprints no longer match the pad. */
  t->paint_force = 1;
  t->paint_h = t->paint_w = 0;
  t->home = is_home(t);
  t->side_w = 0;
  t->ask_w = 0;
  t->todo_rows = 0;
  int pad = t->rows >= 20 ? 1 : 0;
  int topbar = (!t->home && t->rows >= 12) ? 1 : 0;
  /* 旁问 split hides Seat Deck and needs a wide terminal. */
  int split = !t->home && t->show_side_ask && t->cols >= 100;

  if (t->home) {
    t->in_w = t->cols - 8 < 72 ? t->cols - 8 : 72;
    if (t->in_w < 24)
      t->in_w = t->cols - 2;
    t->in_x = (t->cols - t->in_w) / 2;
  } else {
    if (!split && t->show_side && t->cols >= 110)
      t->side_w = clampi(t->cols / 5, 28, 36);
    if (split)
      t->ask_w = t->cols / 2;
    int mw = t->cols - t->side_w - t->ask_w;
    t->in_x = 1;
    t->in_w = mw - 2;
  }
  t->input_rows = input_visual_rows(t);
  t->in_h = t->input_rows + 1 + 2 * pad;
  if (t->in_h > t->rows - 2 - topbar) {
    t->input_rows = clampi(t->rows - 3 - topbar, 1, INPUT_MAX_ROWS);
    t->in_h = t->input_rows + 1;
  }

  if (t->home) {
    /* Compact vertical rhythm: brand + tagline + composer, not a huge void. */
    int block = 3 + t->in_h + 3;
    int top = (t->rows - 1 - block) / 2;
    if (top < 1)
      top = 1;
    t->in_y = clampi(top + 3, 0, t->rows - 1 - t->in_h);
    t->log_x = t->log_y = 0;
    t->logw = tui_newwin(t->rows - 1, t->cols, 0, 0);
    t->status = tui_newwin(1, t->cols - 2, t->rows - 1, 1);
  } else {
    int mw = t->cols - t->side_w - t->ask_w;
    t->in_y = t->rows - 1 - t->in_h;
    int total = 0;
    int open = t->show_todo && !t->side_w && !split ? todo_open_items(t->todo, &total) : 0;
    if (open && t->rows >= 16)
      t->todo_rows = 1 + (total < TODO_PANEL_MAX ? total : TODO_PANEL_MAX);
    t->log_x = 1;
    t->log_y = topbar;
    if (topbar)
      t->header = tui_newwin(1, mw, 0, 0);
    int log_h = t->in_y - 1 - t->todo_rows - t->log_y;
    if (log_h < 1) {
      t->todo_rows = 0;
      log_h = t->in_y - t->log_y > 0 ? t->in_y - t->log_y : 1;
    }
    t->logw = tui_newwin(log_h, mw - 2, t->log_y, 1);
    if (t->todo_rows)
      t->todow = tui_newwin(t->todo_rows, mw - 2, t->log_y + log_h, 1);
    t->status = tui_newwin(1, mw - 2, t->rows - 1, 1);
    /* Sidebar runs the full height, OpenCode-style. */
    if (t->side_w)
      t->side = tui_newwin(t->rows, t->side_w, 0, mw);
    if (split) {
      int ax = mw;
      t->ask_log_x = ax + 1;
      t->ask_log_y = topbar;
      t->ask_in_h = t->in_h;
      t->ask_in_y = t->in_y;
      t->ask_in_x = ax + 1;
      t->ask_in_w = t->ask_w - 2;
      t->ask_log_h = t->ask_in_y - t->ask_log_y;
      if (t->ask_log_h < 1)
        t->ask_log_h = 1;
      if (topbar) {
        /* Extend header across both panes when split. */
        drop_win(&t->header);
        t->header = tui_newwin(1, t->cols - t->side_w, 0, 0);
      }
      t->ask_log = tui_newwin(t->ask_log_h, t->ask_w - 2, t->ask_log_y,
                              t->ask_log_x);
      t->ask_input =
          tui_newwin(t->ask_in_h, t->ask_in_w, t->ask_in_y, t->ask_in_x);
    }
  }
  t->input = tui_newwin(t->in_h, t->in_w, t->in_y, t->in_x);
  if (HAS_COLOR()) {
    if (t->logw)
      wbkgdset(t->logw, COLOR_PAIR(CP_PANEL));
    if (t->status)
      wbkgdset(t->status, COLOR_PAIR(CP_PANEL));
    if (t->input)
      wbkgdset(t->input, COLOR_PAIR(CP_BOX));
    if (t->header)
      wbkgdset(t->header, COLOR_PAIR(CP_TOPBAR));
    if (t->side)
      wbkgdset(t->side, COLOR_PAIR(CP_SIDE));
    if (t->ask_log)
      wbkgdset(t->ask_log, COLOR_PAIR(CP_PANEL));
    if (t->ask_input)
      wbkgdset(t->ask_input, COLOR_PAIR(CP_BOX));
  }
  /* Side/status refreshes must not steal the terminal cursor from input. */
  if (t->side)
    leaveok(t->side, TRUE);
  if (t->status)
    leaveok(t->status, TRUE);
  if (t->header)
    leaveok(t->header, TRUE);
  if (t->todow)
    leaveok(t->todow, TRUE);
  if (t->ask_log)
    leaveok(t->ask_log, TRUE);
  if (t->logw)
    scrollok(t->logw, FALSE);
  if (t->ask_log)
    scrollok(t->ask_log, FALSE);
  if (t->input) {
    keypad(t->input, TRUE);
    wtimeout(t->input, 80);
  }
  if (t->ask_input) {
    keypad(t->ask_input, TRUE);
    wtimeout(t->ask_input, 80);
  }
  apply_mouse(t);
}

void redraw_all(tui_t *t);
static int start_turn(tui_t *t, char *prompt); /* takes ownership of prompt */

void layout_maybe_grow_input(tui_t *t) {
  int need = input_visual_rows(t);
  if (need != t->input_rows) {
    layout(t);
    wtimeout(t->input, 80);
    redraw_all(t);
  } else {
    draw_input_f(t);
  }
}

void update_completion(tui_t *t);

static void input_changed(tui_t *t) {
  t->hist_browse = -1;
  t->comp_off = 0;
  update_completion(t);
}

void input_insert(tui_t *t, const char *p, size_t n) {
  if (t->in_len + n >= INPUT_CAP)
    return;
  memmove(t->inbuf + t->cur + n, t->inbuf + t->cur, t->in_len - t->cur);
  memcpy(t->inbuf + t->cur, p, n);
  t->in_len += n;
  t->cur += n;
  t->inbuf[t->in_len] = 0;
  if (!t->in_paste)
    input_changed(t);
}

void input_erase(tui_t *t, size_t from, size_t to) {
  if (to > t->in_len)
    to = t->in_len;
  if (from >= to)
    return;
  memmove(t->inbuf + from, t->inbuf + to, t->in_len - to);
  t->in_len -= to - from;
  t->inbuf[t->in_len] = 0;
  if (t->cur >= to)
    t->cur -= to - from;
  else if (t->cur > from)
    t->cur = from;
  input_changed(t);
}

void input_set(tui_t *t, const char *s) {
  snprintf(t->inbuf, sizeof(t->inbuf), "%s", s ? s : "");
  t->in_len = strlen(t->inbuf);
  t->cur = t->in_len;
  input_changed(t);
}

static void input_clear(tui_t *t) { input_set(t, ""); }

static void input_put_wc(tui_t *t, wchar_t wc) {
  char mb[8];
  int n = os_utf8_encode((unsigned long)wc, mb);
  if (n <= 0)
    return;
  input_insert(t, mb, (size_t)n);
}

static void input_put_byte(tui_t *t, char ch) { input_insert(t, &ch, 1); }

static size_t next_len(const tui_t *t, size_t at) {
  if (at >= t->in_len)
    return 0;
  size_t i = at + 1;
  while (i < t->in_len && ((unsigned char)t->inbuf[i] & 0xC0) == 0x80)
    i++;
  return i - at;
}

static size_t line_start(const tui_t *t, size_t at) {
  while (at > 0 && t->inbuf[at - 1] != '\n')
    at--;
  return at;
}

static size_t line_end(const tui_t *t, size_t at) {
  while (at < t->in_len && t->inbuf[at] != '\n')
    at++;
  return at;
}

static int is_word(unsigned char c) { return c >= 0x80 || isalnum(c) || c == '_'; }

static size_t word_left(const tui_t *t, size_t at) {
  while (at > 0 && !is_word((unsigned char)t->inbuf[at - 1]))
    at--;
  while (at > 0 && is_word((unsigned char)t->inbuf[at - 1]))
    at--;
  return at;
}

static size_t word_right(const tui_t *t, size_t at) {
  while (at < t->in_len && !is_word((unsigned char)t->inbuf[at]))
    at++;
  while (at < t->in_len && is_word((unsigned char)t->inbuf[at]))
    at++;
  return at;
}

static size_t input_hit(const tui_t *t, int want_row, int want_col);

/* Move to the previous/next visual row (soft-wrapped or not) keeping the
 * screen column. Returns 0 when already on the first/last row. */
static int input_line_move(tui_t *t, int dir) {
  int cr, cc;
  int rows = input_layout(t, NULL, NULL, &cr, &cc);
  if (cr + dir < 0 || cr + dir >= rows)
    return 0;
  t->cur = input_hit(t, cr + dir, cc);
  return 1;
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
  input_set(t, t->prompt_hist[idx]);
  t->hist_browse = idx;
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

/* --- hooks (may run on worker thread) ------------------------------------- */

static void on_status(const char *msg, void *ud) {
  tui_t *t = ud;
  tui_lock(t);
  set_status_locked(t, msg);
  tui_unlock(t);
}

static void on_attach_progress(int index, int count, const char *name,
                               long long done, long long total, void *ud) {
  tui_t *t = ud;
  tui_lock(t);
  if (index < 0) {
    t->attach_prog_active = 0;
    t->attach_cancelling = 0;
    t->attach_prog_done = 0;
    t->attach_prog_total = 0;
    t->attach_prog_name[0] = 0;
  } else {
    t->attach_prog_active = 1;
    t->attach_prog_index = index;
    t->attach_prog_count = count;
    t->attach_prog_done = done;
    t->attach_prog_total = total;
    snprintf(t->attach_prog_name, sizeof(t->attach_prog_name), "%s",
             name ? name : "");
  }
  tui_mark_dirty(t);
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
      b->expanded = t->show_thinking;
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

  int op = strcmp(phase, "open") == 0;
  int idx = find_tool_block(t, call->id, call->name, op);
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
  } else if (strcmp(phase, "progress") == 0) {
    /* sub-agent steps: "explore · grep foo · read_file x" */
    snprintf(b->meta, sizeof(b->meta), "%s", detail ? detail : "running");
    set_status_locked(t, detail ? detail : "sub-agent…");
  } else if (strcmp(phase, "denied") == 0) {
    snprintf(b->meta, sizeof(b->meta), "denied");
    block_set_body(b, "denied by user", strlen("denied by user"));
    b->finished = 1;
    set_status_locked(t, "tool denied");
  } else if (strcmp(phase, "done") == 0) {
    snprintf(b->meta, sizeof(b->meta), "%s", detail ? detail : "done");
    if (!b->body || !b->body[0])
      attach_tool_output_from_session(t, b);
    /* Auto-expand write/patch cards so diffs are visible like OpenCode. */
    if (cst_tool_is_write(call->name))
      b->expanded = 1;
    b->finished = 1;
    set_status_locked(t, "tool done");
  }

  t->log_scroll = 0;
  tui_mark_dirty(t);
  tui_unlock(t);
}

static void on_tool_result(const ctl_tool_call_t *call, const char *out,
                           size_t len, int exit_code, void *ud) {
  (void)exit_code;
  tui_t *t = ud;
  if (!call)
    return;
  tui_lock(t);
  int idx = find_tool_block(t, call->id, call->name, 0);
  if (idx >= 0) {
    block_t *b = &t->hist.items[idx];
    block_set_body(b, out ? out : "", out ? len : 0);
    char path[256];
    diff_extract_path(b->body, NULL, path, sizeof(path));
    if (path[0])
      block_set_title(b, path);
    tui_mark_dirty(t);
  }
  tui_unlock(t);
}

static int on_permission(const char *tool_name, const char *detail,
                         const char *preview, void *ud) {
  tui_t *t = ud;
  tui_lock(t);
  snprintf(t->perm_tool, sizeof(t->perm_tool), "%s",
           tool_name ? tool_name : "tool");
  size_t sbl = strlen(CST_PERM_SANDBOX);
  t->perm_sandbox = detail && strncmp(detail, CST_PERM_SANDBOX, sbl) == 0;
  const char *dsrc = !detail ? "" : t->perm_sandbox ? detail + sbl : detail;
  if (t->perm_sandbox) {
    size_t dl = strlen(dsrc);
    if (dl >= sizeof(t->perm_detail)) {
      dsrc += dl - (sizeof(t->perm_detail) - 1);
      while ((*dsrc & 0xC0) == 0x80)
        dsrc++;
    }
  }
  snprintf(t->perm_detail, sizeof(t->perm_detail), "%s", dsrc);
  free(t->perm_preview);
  t->perm_preview = preview ? xstrdup(preview) : NULL;
  t->perm_prefix[0] = 0;
  if (preview && strcmp(t->perm_tool, "run_shell") == 0)
    cst_perms_suggest_prefix(preview, t->perm_prefix, sizeof(t->perm_prefix));
  t->perm_scroll = 0;
  t->awaiting_perm = 1;
  t->perm_ans = -1;
  t->perm_ask = 1;
  tui_mark_dirty(t);
  tui_unlock(t);

  for (;;) {
    tui_lock(t);
    int ans = t->perm_ans;
    if (ans >= 0) {
      t->awaiting_perm = 0;
      t->perm_ask = 0;
      free(t->perm_preview);
      t->perm_preview = NULL;
    }
    tui_unlock(t);
    if (ans >= 0)
      return ans;
    usleep(20000);
  }
}

static int on_ask_user(const char *q, const char *opts, char *ans,
                       size_t ans_sz, void *ud) {
  tui_t *t = ud;
  tui_lock(t);
  snprintf(t->ask_q, sizeof(t->ask_q), "%s", q ? q : "");
  t->ask_nopts = 0;
  for (const char *p = opts; p && *p && t->ask_nopts < ASK_OPTS_MAX;) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    while (len && (p[len - 1] == '\r' || p[len - 1] == ' '))
      len--;
    if (len)
      snprintf(t->ask_opts[t->ask_nopts++], sizeof(t->ask_opts[0]), "%.*s",
               (int)len, p);
    if (!nl)
      break;
    p = nl + 1;
  }
  t->ask_sel = 0;
  t->ask_buf[0] = 0;
  t->ask_done = 0;
  t->ask_pending = 1;
  tui_mark_dirty(t);
  tui_unlock(t);
  for (;;) {
    tui_lock(t);
    int done = t->ask_done;
    if (done) {
      t->ask_pending = 0;
      t->ask_done = 0;
      snprintf(ans, ans_sz, "%s", t->ask_buf);
    }
    int rc = t->ask_rc;
    tui_unlock(t);
    if (done)
      return rc;
    usleep(20000);
  }
}

static void on_todo(const char *text, void *ud) {
  tui_t *t = ud;
  tui_lock(t);
  free(t->todo);
  t->todo = text && text[0] ? xstrdup(text) : NULL;
  t->need_layout = 1;
  tui_mark_dirty(t);
  tui_unlock(t);
}

/* --- modals drawn over the transcript ------------------------------------- */

static void modal_footer(tui_t *t, int h, int w, const char *keys) {
  wmove(t->logw, h - 1, 0);
  wclrtoeol(t->logw);
  wattron(t->logw, A_REVERSE);
  draw_ansi_line(t->logw, h - 1, w, keys, CP_PRIMARY, 1, 0);
  wattroff(t->logw, A_REVERSE);
}

static void draw_perm_modal(tui_t *t) {
  int h, w;
  getmaxyx(t->logw, h, w);
  werase(t->logw);
  if (HAS_COLOR())
    wbkgd(t->logw, COLOR_PAIR(CP_PANEL));
  dlines_t dl = {0};
  char head[700];
  if (t->perm_sandbox)
    snprintf(head, sizeof(head),
             "Blocked by the sandbox. Rerun outside the sandbox?");
  else
    snprintf(head, sizeof(head), "Allow %s?", t->perm_tool);
  dlines_push(&dl, head, CP_PRIMARY, 1, 0);
  int is_shell = strcmp(t->perm_tool, "run_shell") == 0;
  if (t->perm_sandbox) {
    push_wrapped(&dl, "  $ ", t->perm_preview ? t->perm_preview : "", w,
                 CP_TOOL, 1, 0, 0);
    dlines_push(&dl, "", 0, 0, 0);
    push_wrapped(&dl, "  ", "sandboxed output (tail):", w, CP_MUTED, 0, 0, 0);
    push_diff_or_body(&dl, t->perm_detail, w, CP_MUTED, 1, 100000, 0);
  } else if (is_shell && t->perm_preview) {
    push_wrapped(&dl, "  $ ", t->perm_preview, w, CP_TOOL, 1, 0, 0);
  } else {
    push_wrapped(&dl, "  ", t->perm_detail, w, CP_MUTED, 0, 0, 0);
    if (t->perm_preview && t->perm_preview[0]) {
      dlines_push(&dl, "", 0, 0, 0);
      push_diff_or_body(&dl, t->perm_preview, w, CP_MUTED, 1, 100000, 1);
    }
  }
  int body_h = h - 1;
  int max_scroll = dl.n > body_h ? dl.n - body_h : 0;
  if (t->perm_scroll > max_scroll)
    t->perm_scroll = max_scroll;
  if (t->perm_scroll < 0)
    t->perm_scroll = 0;
  for (int r = 0; r < body_h && t->perm_scroll + r < dl.n; r++) {
    dline_t *L = &dl.lines[t->perm_scroll + r];
    draw_ansi_line(t->logw, r, w, L->text, L->pair, L->bold, L->dim);
  }
  char keys[400];
  int k = t->perm_sandbox
              ? snprintf(keys, sizeof(keys), " [y] rerun once outside")
              : snprintf(keys, sizeof(keys),
                         " [y] allow once  [a] always allow %s", t->perm_tool);
  if (t->perm_prefix[0])
    k += snprintf(keys + k, sizeof(keys) - (size_t)k,
                  "  [p] always allow `%.60s …`", t->perm_prefix);
  snprintf(keys + k, sizeof(keys) - (size_t)k, "  [n/Esc] %s%s",
           t->perm_sandbox ? "keep result" : "deny",
           max_scroll ? "  ↑↓ scroll" : "");
  modal_footer(t, h, w, keys);
  dlines_free(&dl);
  wrefresh(t->logw);
}

static void draw_ask_modal(tui_t *t) {
  int h, w;
  getmaxyx(t->logw, h, w);
  werase(t->logw);
  if (HAS_COLOR())
    wbkgd(t->logw, COLOR_PAIR(CP_PANEL));
  dlines_t dl = {0};
  dlines_push(&dl, "The agent asks:", CP_PRIMARY, 1, 0);
  push_wrapped(&dl, "  ", t->ask_q, w, CP_PANEL, 1, 0, 0);
  dlines_push(&dl, "", 0, 0, 0);
  for (int i = 0; i < t->ask_nopts; i++) {
    char line[320];
    snprintf(line, sizeof(line), "%s %d. %s",
             i == t->ask_sel && !t->ask_buf[0] ? (g_ascii ? ">" : "▶") : " ",
             i + 1, t->ask_opts[i]);
    dlines_push(&dl, line, i == t->ask_sel ? CP_PRIMARY : CP_PANEL,
                i == t->ask_sel, 0);
  }
  if (t->ask_nopts)
    dlines_push(&dl, "", 0, 0, 0);
  char typed[1100];
  snprintf(typed, sizeof(typed), "  answer: %s_", t->ask_buf);
  dlines_push(&dl, typed, CP_ASSIST, 0, 0);
  int start = dl.n > h - 1 ? dl.n - (h - 1) : 0;
  for (int r = 0; r < h - 1 && start + r < dl.n; r++) {
    dline_t *L = &dl.lines[start + r];
    draw_ansi_line(t->logw, r, w, L->text, L->pair, L->bold, L->dim);
  }
  modal_footer(t, h, w,
               t->ask_nopts ? " ↑↓/1-9 pick · type your own answer · Enter "
                              "send · Esc dismiss"
                            : " type your answer · Enter send · Esc dismiss");
  dlines_free(&dl);
  wrefresh(t->logw);
}

/* --- modal picker (↑↓ Enter Esc) ------------------------------------------ */

static int ci_contains(const char *hay, const char *needle) {
  if (!needle[0])
    return 1;
  for (const char *h = hay; *h; h++) {
    size_t i = 0;
    while (needle[i] && h[i] &&
           tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i]))
      i++;
    if (!needle[i])
      return 1;
  }
  return 0;
}

/* Centered dialog over the current screen: type to filter, ↑↓ / wheel to
 * move, Enter or click to pick. items: n labels (each ≤127 chars). Returns
 * the original index or -1. */
int picker_run(tui_t *t, const char *title, char items[][128], int n,
                      int cur_idx) {
  if (n <= 0)
    return -1;
  if (cur_idx >= n)
    cur_idx = -1; /* -1: no current item */
  int *vis = malloc((size_t)n * sizeof(int));
  if (!vis)
    return -1;
  char query[64] = "";
  size_t qlen = 0;
  int sel = 0, top = 0, result = -1, nv = 0;
  int first = 1, last_dh = -1, last_dw = -1;
  WINDOW *dlg = NULL;
  curs_set(0);

  for (;;) {
    nv = 0;
    for (int i = 0; i < n; i++)
      if (ci_contains(items[i], query))
        vis[nv++] = i;
    if (first) {
      for (int k = 0; k < nv; k++)
        if (vis[k] == cur_idx)
          sel = k;
      first = 0;
    }
    if (sel >= nv)
      sel = nv > 0 ? nv - 1 : 0;

    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    int dw = cols - 4 < 80 ? cols - 4 : 80;
    int list_h = rows - 10;
    if (list_h > n)
      list_h = n;
    if (list_h < 1)
      list_h = 1;
    int dh = list_h + 5;
    if (dh > rows)
      dh = rows;
    if (dw < 10)
      dw = cols;
    int dy = (rows - dh) / 2, dx = (cols - dw) / 2;
    if (sel < top)
      top = sel;
    if (sel >= top + list_h)
      top = sel - list_h + 1;
    if (top > 0 && top + list_h > nv)
      top = nv > list_h ? nv - list_h : 0;

    drop_win(&dlg);
    if (last_dh >= 0 && (dh != last_dh || dw != last_dw))
      redraw_all(t); /* uncover what a larger dialog hid */
    last_dh = dh;
    last_dw = dw;
    dlg = tui_newwin(dh, dw, dy, dx);
    if (!dlg)
      break;
    keypad(dlg, TRUE);
    wtimeout(dlg, -1);
    if (HAS_COLOR())
      wbkgd(dlg, COLOR_PAIR(CP_BOX));
    werase(dlg);
    draw_ansi_at(dlg, 1, 2, dw - 8, title ? title : "Select", CP_BOX_BRIGHT, 1,
                 0);
    draw_ansi_at(dlg, 1, dw - 5, 3, "esc", CP_BOX_MUTED, 0, 0);
    if (qlen)
      draw_ansi_at(dlg, 2, 2, dw - 4, query, CP_BOX, 0, 0);
    else
      draw_ansi_at(dlg, 2, 2, dw - 4, "Search", CP_BOX_MUTED, 0, 0);
    for (int i = 0; i < list_h && top + i < nv && 4 + i < dh; i++) {
      int k = top + i, idx = vis[k], y = 3 + i + 1;
      int on = k == sel;
      int pair = on ? CP_SEL : CP_BOX;
      int attrs = HAS_COLOR() ? (int)COLOR_PAIR(pair) : (on ? A_REVERSE : 0);
      for (int x = 1; x < dw - 1; x++)
        put_wc(dlg, y, x, L' ', attrs);
      int used = draw_ansi_at(dlg, y, 2, 2,
                              idx == cur_idx ? (g_ascii ? "*" : "●") : " ",
                              on ? CP_SEL : CP_BOX_ACCENT, 0, 0);
      draw_ansi_at(dlg, y, 2 + used + 1, dw - 6, items[idx],
                   on ? CP_SEL : CP_BOX, on, 0);
    }
    if (nv == 0)
      draw_ansi_at(dlg, 4, 2, dw - 4, "No matches", CP_BOX_MUTED, 0, 0);
    wrefresh(dlg);

    wint_t wch = 0;
    int rc = tui_wget_wch(dlg, &wch);
    if (rc == ERR)
      continue;
    if (rc == KEY_CODE_YES) {
      if (wch == KEY_UP && sel > 0)
        sel--;
      else if (wch == KEY_DOWN && sel + 1 < nv)
        sel++;
      else if (wch == KEY_PPAGE)
        sel = sel > list_h ? sel - list_h : 0;
      else if (wch == KEY_NPAGE)
        sel = sel + list_h < nv ? sel + list_h : (nv > 0 ? nv - 1 : 0);
      else if (wch == KEY_BACKSPACE && qlen)
        query[qlen -= utf8_prev_len(query, qlen)] = 0, sel = 0, top = 0;
      else if (wch == KEY_ENTER && nv > 0) {
        result = vis[sel];
        break;
      } else if (wch == KEY_RESIZE) {
        drop_win(&dlg);
        clearok(curscr, TRUE);
        layout(t);
        redraw_all(t);
      } else if (wch == KEY_MOUSE) {
        MEVENT evs[MOUSE_RUN_MAX], ev;
        int ne = get_mouse_run(evs, MOUSE_RUN_MAX), k0 = ne - 1;
        if (ne == 0)
          continue;
        for (int i = 0; i < ne; i++)
          if (evs[i].bstate & (BUTTON1_PRESSED | BUTTON1_CLICKED))
            k0 = i; /* a click anywhere in the run wins over its release */
        ev = evs[k0];
        if (ev.bstate & BUTTON4_PRESSED) {
          if (sel > 0)
            sel--;
        } else if (ev.bstate & BUTTON5_PRESSED) {
          if (sel + 1 < nv)
            sel++;
        } else if (ev.bstate & (BUTTON1_PRESSED | BUTTON1_CLICKED)) {
          int k = top + (ev.y - dy - 4);
          if (ev.y < dy || ev.y >= dy + dh || ev.x < dx || ev.x >= dx + dw)
            break; /* click outside cancels */
          if (ev.y >= dy + 4 && k >= 0 && k < nv) {
            result = vis[k];
            break;
          }
        }
      }
      continue;
    }
    if (wch == 10 || wch == 13) {
      if (nv > 0) {
        result = vis[sel];
        break;
      }
      continue;
    }
    if (wch == 27 || wch == 3) /* Esc / Ctrl+C */
      break;
    if (wch == 127 || wch == 8) {
      if (qlen)
        query[qlen -= utf8_prev_len(query, qlen)] = 0;
      sel = top = 0;
      continue;
    }
    if (wch == 21) { /* Ctrl+U */
      qlen = 0;
      query[0] = 0;
      continue;
    }
    if (wch == 14 || wch == 16) { /* Ctrl+N / Ctrl+P */
      if (wch == 14 && sel + 1 < nv)
        sel++;
      else if (wch == 16 && sel > 0)
        sel--;
      continue;
    }
    if (iswprint(wch)) {
          char mb[8];
          int k = os_utf8_encode((unsigned long)(wchar_t)wch, mb);
          if (k > 0 && qlen + (size_t)k < sizeof(query)) {
            memcpy(query + qlen, mb, (size_t)k);
            qlen += (size_t)k;
            query[qlen] = 0;
            sel = top = 0;
          }
    }
  }

  drop_win(&dlg);
  free(vis);
  curs_set(1);
  layout(t);
  redraw_all(t);
  return result;
}

/* Full-screen hidden input (API keys). Returns 0 with out filled, -1 on
 * Esc / Ctrl+C. */
int secret_input_run(tui_t *t, const char *title, const char *hint,
                            char *out, size_t n) {
  size_t len = 0;
  out[0] = 0;
  int rc = -1;
  wtimeout(stdscr, -1);
  keypad(stdscr, TRUE);
  curs_set(1);
  for (;;) {
    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    (void)rows;
    werase(stdscr);
    if (HAS_COLOR())
      wbkgd(stdscr, COLOR_PAIR(CP_PANEL));
    if (HAS_COLOR())
      attron(COLOR_PAIR(CP_PRIMARY) | A_BOLD);
    mvprintw(1, 2, "%.*s", cols - 4, title);
    if (HAS_COLOR())
      attroff(COLOR_PAIR(CP_PRIMARY) | A_BOLD);
    if (HAS_COLOR())
      attron(COLOR_PAIR(CP_MUTED));
    mvprintw(2, 2, "%.*s", cols - 4, hint);
    mvprintw(6, 2, "%.*s", cols - 4,
             "Enter save · Esc cancel · Ctrl+U clear · paste works");
    if (HAS_COLOR())
      attroff(COLOR_PAIR(CP_MUTED));
    int room = cols - 12 > 1 ? cols - 12 : 1;
    int shown = (int)len < room ? (int)len : room;
    mvprintw(4, 2, "key: ");
    for (int i = 0; i < shown; i++)
      addch('*');
    if ((int)len > shown)
      addstr("…");
    move(4, 7 + shown);
    refresh();

    wint_t wch = 0;
    int r = tui_wget_wch(stdscr, &wch);
    if (r == ERR)
      continue;
    if (r == KEY_CODE_YES) {
      if (wch == KEY_BACKSPACE && len > 0)
        out[--len] = 0;
      else if (wch == KEY_ENTER && len > 0) {
        rc = 0;
        break;
      }
      continue;
    }
    if (wch == 10 || wch == 13) {
      if (len > 0) {
        rc = 0;
        break;
      }
      continue;
    }
    if (wch == 27 || wch == 3)
      break;
    if (wch == 127 || wch == 8) {
      if (len > 0)
        out[--len] = 0;
      continue;
    }
    if (wch == 21) {
      len = 0;
      out[0] = 0;
      continue;
    }
    if (wch > 32 && wch < 127 && len + 1 < n) {
      out[len++] = (char)wch;
      out[len] = 0;
    }
  }
  if (rc != 0)
    memset(out, 0, n);
  layout(t);
  wtimeout(t->input, 80);
  keypad(t->input, TRUE);
  redraw_all(t);
  return rc;
}

/* Saved / env key for the provider, else ask for one and save it. */
/* --- /models probe ---------------------------------------------------------
 * File-scope so a probe still running when the TUI exits writes nowhere
 * stale. */


typedef struct {
  char provider[32];
  char base[512];
  char key[512];
  int have_cache; /* a cached list is showing: keep it if the fetch fails */
} probe_arg_t;

pthread_mutex_t g_am_mu = PTHREAD_MUTEX_INITIALIZER;
am_state_t g_am;
volatile int g_am_changed;
volatile int g_am_threads;

void am_store(const char *provider, int r, char ids[][128],
              const char *err) {
  pthread_mutex_lock(&g_am_mu);
  if (strcmp(g_am.provider, provider) == 0) {
    g_am.state = r >= 0 ? AM_OK : r == CST_MODELS_AUTH ? AM_AUTH : AM_FAILED;
    g_am.n = r > 0 ? r : 0;
    for (int i = 0; i < g_am.n; i++)
      memcpy(g_am.ids[i], ids[i], 128);
    snprintf(g_am.err, sizeof(g_am.err), "%s", err ? err : "");
    g_am_changed = 1;
  }
  pthread_mutex_unlock(&g_am_mu);
}

static void *probe_thread(void *arg) {
  probe_arg_t *a = arg;
  static char ids[AM_MAX][128]; /* one probe runs per provider switch */
  char err[256];
  int r = cst_ps_fetch(a->provider, a->base, a->key, ids, AM_MAX, err,
                       sizeof(err));
  if (r >= 0 || r == CST_MODELS_AUTH || !a->have_cache)
    am_store(a->provider, r, ids, err);
  memset(a->key, 0, sizeof(a->key));
  free(a);
  pthread_mutex_lock(&g_am_mu);
  g_am_threads--;
  pthread_mutex_unlock(&g_am_mu);
  return NULL;
}

void start_probe(tui_t *t) {
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  if (!cfg || !cfg->api_key[0] || g_am_threads > 0)
    return;
  static char ids[AM_MAX][128];
  int fresh = 0;
  int nc = cst_ps_cached(cfg->provider, ids, AM_MAX, &fresh);
  pthread_mutex_lock(&g_am_mu);
  snprintf(g_am.provider, sizeof(g_am.provider), "%s", cfg->provider);
  pthread_mutex_unlock(&g_am_mu);
  if (nc > 0)
    am_store(cfg->provider, nc, ids, "");
  if (fresh)
    return;
  probe_arg_t *a = calloc(1, sizeof(*a));
  if (!a)
    return;
  snprintf(a->provider, sizeof(a->provider), "%s", cfg->provider);
  snprintf(a->base, sizeof(a->base), "%s", cfg->api_base);
  snprintf(a->key, sizeof(a->key), "%s", cfg->api_key);
  a->have_cache = nc > 0;
  pthread_mutex_lock(&g_am_mu);
  if (nc <= 0) {
    g_am.state = AM_RUNNING;
    g_am.n = 0;
  }
  g_am_threads++;
  pthread_mutex_unlock(&g_am_mu);
  pthread_t th;
  if (os_thread_create(&th, probe_thread, a) != 0) {
    pthread_mutex_lock(&g_am_mu);
    g_am_threads--;
    pthread_mutex_unlock(&g_am_mu);
    free(a);
    return;
  }
  pthread_detach(th);
}

/* Copies the API model list for provider; returns the count, or -1 if none
 * is known yet. */
int am_models(const char *provider, char out[][128], int max) {
  int n = -1;
  pthread_mutex_lock(&g_am_mu);
  if (strcmp(g_am.provider, provider) == 0 && g_am.state == AM_OK) {
    n = g_am.n < max ? g_am.n : max;
    for (int i = 0; i < n; i++)
      memcpy(out[i], g_am.ids[i], 128);
  }
  pthread_mutex_unlock(&g_am_mu);
  return n;
}

/* After a probe: flag a model the API does not list; with no model yet
 * (router presets) take the first one listed. */
void am_check_model(tui_t *t) {
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  char msg[400] = "";
  int picked = 0;
  pthread_mutex_lock(&g_am_mu);
  if (cfg && strcmp(g_am.provider, cfg->provider) == 0) {
    if (g_am.state == AM_AUTH) {
      snprintf(msg, sizeof(msg), "the %s API key was rejected — /key to "
                                 "replace it", cfg->provider);
    } else if (g_am.state == AM_OK && g_am.n > 0 && !cfg->model[0]) {
      snprintf(cfg->model, sizeof(cfg->model), "%s", g_am.ids[0]);
      snprintf(msg, sizeof(msg), "model → %.127s (%d listed by %s) — /model "
                                 "to change",
               cfg->model, g_am.n, cfg->provider);
      picked = 1;
    } else if (g_am.state == AM_OK && g_am.n > 0) {
      int found = 0;
      for (int i = 0; i < g_am.n && !found; i++)
        found = strcmp(g_am.ids[i], cfg->model) == 0;
      if (!found)
        snprintf(msg, sizeof(msg), "%s is not in %s's model list — /model "
                                   "to pick one", cfg->model, cfg->provider);
    }
  }
  pthread_mutex_unlock(&g_am_mu);
  if (picked)
    cst_settings_remember(cfg);
  if (msg[0])
    set_status(t, msg);
}

int obtain_key(tui_t *t, const char *provider, char *out, size_t n,
               int force_ask) {
  if (!force_ask && cst_creds_resolve(provider, out, n, NULL) == 0)
    return 0;
  char dir[1024] = "the config directory";
  os_config_dir(dir, sizeof(dir));
  const char *base = cst_ps_base(cst_agent_config(t->agent), provider);
  char title[128], hint[1300];
  snprintf(title, sizeof(title), "API key for %s", provider);
  snprintf(hint, sizeof(hint), "%.200s · saved to %.900s/credentials (only you "
                               "can read it)",
           base, dir);
  char note[300] = "";
  int flags;
  for (;;) {
    if (secret_input_run(t, title, hint, out, n) != 0)
      return -1;
    set_status(t, "checking the key…");
    draw_status_f(t);
    static char ids[AM_MAX][128];
    char err[256];
    int r = -1;
    flags = cst_ps_verify_save(provider, base, out, ids, AM_MAX, &r, err,
                               sizeof(err));
    if (flags == CST_MODELS_AUTH) {
      snprintf(hint, sizeof(hint), "%s rejected that key (%.200s) — paste "
                                   "another one",
               base, err);
      continue;
    }
    pthread_mutex_lock(&g_am_mu);
    snprintf(g_am.provider, sizeof(g_am.provider), "%s", provider);
    pthread_mutex_unlock(&g_am_mu);
    am_store(provider, r, ids, err);
    if (flags & CST_PS_UNVERIFIED)
      snprintf(note, sizeof(note), "could not verify the key (%.200s); "
                                   "saved anyway",
               err);
    break;
  }
  if (flags & CST_PS_UNSAVED)
    set_status(t, "warning: could not save the key; it is used for this run "
                  "only");
  else if (note[0])
    set_status(t, note);
  else
    set_status(t, "API key verified and saved");
  return 0;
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
  hooks.on_attach_progress = on_attach_progress;
  hooks.on_assistant_delta = on_assistant_delta;
  hooks.on_think_delta = on_think_delta;
  hooks.on_tool_event = on_tool_event;
  hooks.on_tool_result = on_tool_result;
  hooks.on_permission = on_permission;
  hooks.on_ask_user = on_ask_user;
  hooks.on_todo = on_todo;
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
    block_t *b = &t->hist.items[i];
    /* Finished cards keep the body their own turn gave them: an older card
     * whose id a later turn reused would otherwise take the newer output. */
    if (b->kind == BLK_TOOL && !b->finished)
      attach_tool_output_from_session(t, b);
  }
  /* The turn is over: whatever it left unfinished (a cancelled call, a
   * provider that never sent `done`) must not adopt the next turn's cards. */
  finish_tool_blocks(t);
  if (rc == 0) {
    const cst_agent_config_t *cfg = cst_agent_config(t->agent);
    block_t *fb = blocks_push(&t->hist);
    if (fb && cfg) {
      char line[256];
      int n = snprintf(line, sizeof(line), "\033[97m%s\033[39m %s %s %s %.1fs",
                       cfg->plan_mode ? "Plan" : "Build", g_ascii ? "-" : "·",
                       cfg->model, g_ascii ? "-" : "·",
                       since_ms(&t->turn_t0) / 1000.0);
      fb->kind = BLK_FOOTER;
      block_set_body(fb, line, n > 0 ? strlen(line) : 0);
    }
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
  tui_lock(t);
  if (t->attach_prog_active)
    t->attach_cancelling = 1;
  tui_unlock(t);
  set_status(t, "cancelling…");
  draw_status_f(t);
}

static void tui_side_ask_close(tui_t *t, const char *reason) {
  (void)reason;
  if (!t->side_ask && !t->show_side_ask)
    return;
  /* discard waits for live==0; the side-turn thread clears live via a
   * private pointer so a NULL t->side_ask mid-race cannot skip set_live. */
  cst_side_ask_discard(&t->side_ask);
  tui_lock(t);
  t->show_side_ask = 0;
  t->side_focus = 0;
  t->ask_in_len = t->ask_cur = 0;
  t->ask_inbuf[0] = 0;
  cst_buf_free(&t->ask_hist);
  cst_buf_free(&t->ask_live);
  memset(&t->ask_hist, 0, sizeof(t->ask_hist));
  memset(&t->ask_live, 0, sizeof(t->ask_live));
  t->need_layout = 1;
  tui_unlock(t);
}

typedef struct {
  tui_t *t;
  char *prompt;
} tui_side_turn_t;

static void on_tui_side_delta(const char *text, size_t len, void *ud) {
  tui_t *t = ud;
  pthread_mutex_lock(&t->mu);
  cst_buf_append(&t->ask_live, text, len);
  t->ask_dirty = 1;
  t->dirty = 1;
  pthread_mutex_unlock(&t->mu);
}

static void on_tui_side_end(int rc, const char *err, void *ud) {
  tui_t *t = ud;
  pthread_mutex_lock(&t->mu);
  if (t->ask_live.buf && t->ask_live.len) {
    if (t->ask_hist.len)
      cst_buf_puts(&t->ask_hist, "\n\n");
    cst_buf_append(&t->ask_hist, t->ask_live.buf, t->ask_live.len);
    cst_buf_free(&t->ask_live);
    memset(&t->ask_live, 0, sizeof(t->ask_live));
  }
  if (rc != 0 && err && err[0]) {
    if (t->ask_hist.len)
      cst_buf_puts(&t->ask_hist, "\n");
    cst_buf_printf(&t->ask_hist, "(旁问错误: %s)", err);
  }
  /* Capture only here. end_turn / clear live stay in the thread after
   * run_turn returns so a second submit cannot overlap the same agent. */
  if (t->side_ask)
    cst_side_ask_capture_answer(t->side_ask);
  t->ask_dirty = 1;
  t->dirty = 1;
  pthread_mutex_unlock(&t->mu);
}

static void *tui_side_turn_main(void *arg) {
  tui_side_turn_t *ta = arg;
  tui_t *t = ta->t;
  /* Keep a private handle: discard nulls t->side_ask while we still need
   * to clear live so the waiter can finish. */
  cst_side_ask_t *ask = t->side_ask;
  cst_agent_hooks_t hooks;
  memset(&hooks, 0, sizeof(hooks));
  hooks.on_assistant_delta = on_tui_side_delta;
  hooks.on_turn_end = on_tui_side_end;
  hooks.userdata = t;
  char err[512] = "";
  cst_agent_t *child = ask ? cst_side_ask_agent(ask) : NULL;
  if (child)
    (void)cst_agent_run_turn_ex(child, ta->prompt, &hooks, err, sizeof(err));
  else
    on_tui_side_end(-1, "side ask branch gone", t);
  free(ta->prompt);
  free(ta);
  if (ask) {
    cst_side_ask_end_turn(ask);
    cst_side_ask_set_live(ask, 0);
  }
  return NULL;
}

void tui_side_ask_toggle(tui_t *t) {
  if (t->show_side_ask) {
    tui_side_ask_close(t, "off");
    set_status(t, "旁问已关闭");
    t->need_layout = 1;
    return;
  }
  if (t->cols < 100) {
    set_status(t, "旁问分屏需要至少 100 列终端宽度");
    return;
  }
  char err[256] = "";
  cst_side_ask_t *ask = cst_side_ask_start(t->agent, err, sizeof(err));
  if (!ask) {
    set_status(t, err[0] ? err : "无法启动旁问");
    return;
  }
  t->side_ask = ask;
  t->show_side_ask = 1;
  t->side_focus = 1;
  t->need_layout = 1;
  cst_buf_printf(&t->ask_hist, "分支 %s · 只读\n提问后主进程输入会丢弃本分支。",
                 cst_side_ask_id(ask));
  set_status(t, "旁问已打开（Tab 切换焦点，Enter 发送）");
}

void tui_side_ask_inject(tui_t *t) {
  if (!t->side_ask) {
    set_status(t, "没有活动的旁问分支");
    return;
  }
  if (t->busy) {
    set_status(t, "主进程忙，结束后再注入");
    return;
  }
  char *ans = cst_side_ask_dup_answer(t->side_ask);
  if (!ans || !ans[0]) {
    free(ans);
    set_status(t, "旁问尚无结论可注入");
    return;
  }
  char err[256] = "";
  char sid[64];
  snprintf(sid, sizeof(sid), "%s", cst_side_ask_id(t->side_ask));
  if (cst_side_ask_inject(t->agent, sid, ans, err, sizeof(err)) != 0) {
    free(ans);
    set_status(t, err[0] ? err : "注入失败");
    return;
  }
  free(ans);
  set_status(t, "已注入旁问结论到主会话");
  push_system_line(t, "%s", cst_tr(CST_STR_SIDE_ASK_INJECTED));
}

int tui_side_ask_submit(tui_t *t) {
  if (!t->show_side_ask) {
    tui_side_ask_toggle(t);
    if (!t->show_side_ask)
      return -1;
  }
  if (!t->side_ask) {
    set_status(t, "没有旁问分支");
    return -1;
  }
  if (cst_side_ask_busy(t->side_ask)) {
    set_status(t, "旁问进行中…");
    return -1;
  }
  if (t->ask_in_len == 0)
    return -1;
  char err[256] = "";
  if (cst_side_ask_begin_turn(t->side_ask, err, sizeof(err)) != 0) {
    set_status(t, err[0] ? err : "无法开始旁问");
    return -1;
  }
  char *prompt = xstrndup(t->ask_inbuf, t->ask_in_len);
  if (!prompt) {
    cst_side_ask_end_turn(t->side_ask);
    cst_side_ask_set_live(t->side_ask, 0);
    return -1;
  }
  if (t->ask_hist.len)
    cst_buf_puts(&t->ask_hist, "\n\n");
  cst_buf_printf(&t->ask_hist, "你: %s\n", prompt);
  cst_buf_free(&t->ask_live);
  memset(&t->ask_live, 0, sizeof(t->ask_live));
  t->ask_in_len = t->ask_cur = 0;
  t->ask_inbuf[0] = 0;
  tui_side_turn_t *ta = calloc(1, sizeof(*ta));
  if (!ta) {
    free(prompt);
    cst_side_ask_end_turn(t->side_ask);
    cst_side_ask_set_live(t->side_ask, 0);
    return -1;
  }
  ta->t = t;
  ta->prompt = prompt;
  pthread_t th;
  if (os_thread_create(&th, tui_side_turn_main, ta) != 0) {
    free(prompt);
    free(ta);
    cst_side_ask_end_turn(t->side_ask);
    cst_side_ask_set_live(t->side_ask, 0);
    set_status(t, "无法启动旁问线程");
    return -1;
  }
  pthread_detach(th);
  set_status(t, "旁问中…");
  return 0;
}

static int begin_turn(tui_t *t, char *prompt) {
  /* Main-user input discards the 旁问 branch (same as WebUI). */
  if (t->side_ask || t->show_side_ask) {
    tui_side_ask_close(t, "main_turn");
    set_status(t, "旁问分支已丢弃（主进程新输入）");
  }
  prompt_hist_push(t, prompt);
  if (!cst_agent_config(t->agent)->model[0]) {
    set_status(t, "no model selected yet — /model to pick one (↑ recalls "
                  "your message)");
    free(prompt);
    return -1;
  }
  tui_lock(t);
  block_t *ub = blocks_push(&t->hist);
  if (ub) {
    ub->kind = BLK_USER;
    block_set_title(ub, "You");
    cst_buf_t body = {0};
    cst_buf_puts(&body, prompt);
    for (int k = 0; k < cst_agent_pending_count(t->agent); k++) {
      char d[128];
      if (cst_agent_pending_describe(t->agent, k, d, sizeof(d)) == 0)
        cst_buf_printf(&body, "\n[image %s]", d);
    }
    block_set_body(ub, body.buf ? body.buf : "", body.len);
    cst_buf_free(&body);
    ub->expanded = 1;
  }
  t->think_idx = -1;
  t->log_scroll = 0;
  tui_unlock(t);
  set_status(t, "streaming…");

  turn_arg_t *ta = calloc(1, sizeof(*ta));
  if (!ta) {
    free(prompt);
    return -1;
  }
  ta->t = t;
  ta->prompt = prompt;
  t->busy = 1;
  t->turn_done = 0;
  clock_gettime(CLOCK_MONOTONIC, &t->turn_t0);
  redraw_all(t);
  pthread_t th;
  if (os_thread_create(&th, turn_thread, ta) != 0) {
    t->busy = 0;
    free(prompt);
    free(ta);
    push_system_line(t, "%s", cst_tr(CST_STR_ERR_FAILED_TURN_THREAD));
    status_idle(t);
    redraw_all(t);
    return -1;
  }
  pthread_detach(th);
  return 0;
}

/* Owns prompt. Returns 0 ok, -1 fail, -2 quit. */
static int start_turn(tui_t *t, char *prompt) {
  if (!prompt)
    return -1;
  if (tui_is_slash_command(prompt)) {
    int should_quit = 0;
    handle_slash(t, prompt, &should_quit);
    free(prompt);
    t->log_scroll = 0;
    if (t->need_layout) {
      t->need_layout = 0;
      layout(t);
      wtimeout(t->input, 80);
    }
    redraw_all(t);
    if (should_quit)
      return -2;
    if (t->pending_prompt && !t->busy) {
      char *next = t->pending_prompt;
      t->pending_prompt = NULL;
      return begin_turn(t, next);
    }
    return 0;
  }
  return begin_turn(t, prompt);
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

  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  if (!busy && !tui_is_slash_command(t->inbuf) && !cfg->api_key[0]) {
    char key[512];
    if (obtain_key(t, cfg->provider, key, sizeof(key), 0) != 0) {
      {
        char nk[512];
        cst_trf(CST_STR_NO_API_KEY_FMT, nk, sizeof(nk), cfg->provider);
        push_system_line(t, "%s", nk);
      }
      return 0;
    }
    snprintf(cfg->api_key, sizeof(cfg->api_key), "%s", key);
    memset(key, 0, sizeof(key));
  }

  char *prompt = strdup(t->inbuf);
  input_clear(t);
  layout_maybe_grow_input(t);
  if (!prompt)
    return 0;

  if (busy && tui_is_slash_command(prompt)) {
    int q = 0;
    handle_slash(t, prompt, &q);
    free(prompt);
    redraw_all(t);
    return q ? -2 : 0;
  }
  if (busy) {
    cst_agent_steer(t->agent, prompt, -1, -1);
    push_system_line(t, "%s", cst_tr(CST_STR_NEW_INSTR_SENT));
    set_status(t, "applying new instruction");
    free(prompt);
    draw_status_f(t);
    return 0;
  }
  return start_turn(t, prompt);
}

/* Byte offset nearest to visual (row, col) of the input, matching
 * input_layout's wrapping. */
static size_t input_hit(const tui_t *t, int want_row, int want_col) {
  int row = 0, col = IN_COL;
  int right = (t->in_w > 0 ? t->in_w : t->cols) - 2;
  size_t i = 0, best = t->in_len, last = 0;
  while (i < t->in_len) {
    if (row == want_row && col >= want_col)
      return i;
    if (row > want_row)
      return best;
    if (t->inbuf[i] == '\n') {
      if (row == want_row)
        return i;
      row++;
      col = IN_COL;
      i++;
      continue;
    }
    wchar_t wc;
    size_t eaten;
    utf8_decode(t->inbuf + i, t->in_len - i, &wc, &eaten);
    int cw = utf8_width(wc == L'\t' ? L' ' : wc);
    if (col + cw > right && col > IN_COL) {
      /* offset i would be drawn at the start of the next row */
      if (row == want_row)
        return last;
      row++;
      col = IN_COL;
    }
    best = i + eaten;
    last = i;
    col += cw;
    i += eaten;
  }
  return t->in_len;
}

static void toggle_plan(tui_t *t);
static int run_palette(tui_t *t, int busy, int *quit);
static void after_edit(tui_t *t);

/* Returns -2 to quit (palette → /quit), else 0. */
static int handle_click(tui_t *t, int y, int x, int busy) {
  /* completion rows */
  if (g_comp_y0 >= 0 && t->comp_n > 0 && y >= g_comp_y0 &&
      y < g_comp_y0 + t->comp_n && x >= g_comp_x0 && x < g_comp_x0 + g_comp_w) {
    t->comp_sel = y - g_comp_y0;
    accept_completion(t);
    after_edit(t);
    redraw_all(t);
    return 0;
  }
  /* input box */
  if (y >= t->in_y && y < t->in_y + t->in_h && x >= t->in_x &&
      x < t->in_x + t->in_w) {
    int h = t->input_rows > 0 ? t->input_rows : 1;
    int pad = (t->in_h - h - 1) / 2;
    int ry = y - t->in_y;
    if (ry == pad + h) {
      if (x - t->in_x < IN_COL + 6)
        toggle_plan(t);
      return 0;
    }
    int cr, cc;
    input_layout(t, NULL, NULL, &cr, &cc);
    int top = cr >= h ? cr - h + 1 : 0;
    int row = ry - pad + top;
    if (row < 0)
      row = 0;
    t->cur = input_hit(t, row, x - t->in_x);
    draw_input_f(t);
    return 0;
  }
  /* status row: "ctrl+p commands" */
  if (y == t->rows - 1 && t->cmd_x0 >= 0 && x >= t->cmd_x0 && x <= t->cmd_x1) {
    int quit = 0;
    return run_palette(t, busy, &quit) == -2 || quit ? -2 : 0;
  }
  /* transcript blocks */
  if (!t->home && t->logw) {
    int lh, lw;
    getmaxyx(t->logw, lh, lw);
    int ry = y - t->log_y, rx = x - t->log_x;
    if (ry < 0 || ry >= lh || rx < 0 || rx >= lw || ry >= t->row_blk_cap)
      return 0;
    tui_lock(t);
    int bi = t->row_blk[ry];
    if (bi < 0 || bi >= t->hist.n) {
      tui_unlock(t);
      return 0;
    }
    block_t *b = &t->hist.items[bi];
    if (b->kind == BLK_THINK) {
      t->focus_think_idx = bi;
      b->expanded = !b->expanded;
    } else if (b->kind == BLK_TOOL || b->kind == BLK_JOB) {
      t->last_tool_idx = bi;
      b->expanded = !b->expanded;
    } else {
      tui_unlock(t);
      return 0;
    }
    tui_unlock(t);
    draw_log_f(t);
  }
  return 0;
}

/* Transcript cell under screen (y, x) as display line + column. Outside the
 * transcript returns 0, unless `clamp` pulls the point to its nearest edge. */
static int log_cell(const tui_t *t, int y, int x, int clamp, int *li,
                    int *col) {
  if (t->home || !t->logw)
    return 0;
  int lh, lw;
  getmaxyx(t->logw, lh, lw);
  int ry = y - t->log_y, rx = x - t->log_x;
  if (!clamp && (ry < 0 || ry >= lh || rx < 0 || rx >= lw))
    return 0;
  *li = t->log_start + clampi(ry, 0, lh - 1);
  *col = clampi(rx, 0, lw - 1);
  return 1;
}

static void sel_clear(tui_t *t) {
  int shown = t->sel_state == SEL_DRAG || t->sel_state == SEL_SHOWN;
  t->sel_state = SEL_NONE;
  if (shown)
    draw_log_f(t);
}

static void sel_copy(tui_t *t) {
  int h, w;
  getmaxyx(t->logw, h, w);
  (void)h;
  dlines_t dl = {0};
  /* build_display frees/rebuilds block caches while the turn worker may
   * append bodies — must hold the same lock as draw_log_f. */
  tui_lock(t);
  build_display(t, &dl, w);
  int y1, x1, y2, x2;
  sel_range(t, &dl, &y1, &x1, &y2, &x2);
  cst_selbuf_t b = {0};
  for (int k = y1 < 0 ? 0 : y1; k <= y2 && k < dl.n; k++) {
    const dline_t *L = &dl.lines[k];
    int c1 = k == y1 ? x1 : 0, c2 = k == y2 ? x2 : -1;
    if (k > y1) {
      if (!L->cont)
        cst_selbuf_putc(&b, '\n');
      else if (c1 < L->indent + L->cont_pad)
        c1 = L->indent + L->cont_pad;
    }
    int joined = k < y2 && k + 1 < dl.n && dl.lines[k + 1].cont;
    cst_textsel_append(&b, L->text, L->indent, c1, c2, !joined);
  }
  dlines_free(&dl);
  tui_unlock(t);
  if (b.n && osc52_copy(b.s, b.n)) {
    size_t chars = 0;
    for (size_t i = 0; i < b.n; i++)
      chars += ((unsigned char)b.s[i] & 0xC0) != 0x80;
    char msg[96];
    snprintf(msg, sizeof(msg), "Copied %zu characters (" COPY_VIA ")", chars);
    set_status(t, msg);
    draw_status_f(t);
  }
  cst_selbuf_free(&b);
}

/* Drag while the button is held: extend the selection, scrolling the
 * transcript when the pointer is above or below it. */
static void sel_motion(tui_t *t, int y, int x) {
  int lh, lw;
  getmaxyx(t->logw, lh, lw);
  (void)lw;
  int ry = y - t->log_y;
  if (ry < 0 || ry >= lh) {
    int before = t->log_scroll;
    t->log_scroll += ry < 0 ? 1 : -1;
    if (t->log_scroll < 0)
      t->log_scroll = 0;
    if (t->log_scroll != before)
      draw_log_f(t); /* updates log_start */
  }
  int li, col;
  if (!log_cell(t, y, x, 1, &li, &col))
    return;
  if (t->sel_state == SEL_PRESS && li == t->sel_ay && col == t->sel_ax)
    return;
  t->sel_state = SEL_DRAG;
  t->sel_y = li;
  t->sel_x = col;
  draw_log_f(t);
}

/* Wheel, clicks and drag selection; -2 means quit. */
static int on_mouse(tui_t *t, const MEVENT *ev, int busy) {
  mmask_t b = ev->bstate;
  if (b & BUTTON4_PRESSED) {
    t->log_scroll += SCROLL_SPEED;
    draw_log_f(t);
    return 0;
  }
  if (b & BUTTON5_PRESSED) {
    t->log_scroll -= SCROLL_SPEED;
    if (t->log_scroll < 0)
      t->log_scroll = 0;
    draw_log_f(t);
    return 0;
  }
  if (b & REPORT_MOUSE_POSITION) {
    if (t->sel_state == SEL_PRESS || t->sel_state == SEL_DRAG)
      sel_motion(t, ev->y, ev->x);
    return 0;
  }
  if (b & (BUTTON1_PRESSED | BUTTON1_CLICKED)) {
    sel_clear(t);
    int li, col;
    if (!(b & BUTTON1_PRESSED) || !log_cell(t, ev->y, ev->x, 0, &li, &col))
      return handle_click(t, ev->y, ev->x, busy);
    if (t->sel_clicks && since_ms(&t->sel_click_at) < MULTI_CLICK_MS &&
        li == t->sel_click_y && abs(col - t->sel_click_x) <= 1)
      t->sel_clicks = t->sel_clicks % 3 + 1;
    else
      t->sel_clicks = 1;
    clock_gettime(CLOCK_MONOTONIC, &t->sel_click_at);
    t->sel_click_y = li;
    t->sel_click_x = col;
    t->sel_mode = t->sel_clicks;
    t->sel_ay = t->sel_y = li;
    t->sel_ax = t->sel_x = col;
    t->sel_press_y = ev->y;
    t->sel_press_x = ev->x;
    t->sel_state = t->sel_clicks > 1 ? SEL_DRAG : SEL_PRESS;
    if (t->sel_state == SEL_DRAG)
      draw_log_f(t);
    return 0;
  }
  if (b & BUTTON1_RELEASED) {
    if (t->sel_state == SEL_PRESS) {
      t->sel_state = SEL_NONE;
      return handle_click(t, t->sel_press_y, t->sel_press_x, busy);
    }
    if (t->sel_state == SEL_DRAG) {
      sel_copy(t);
      t->sel_state = SEL_SHOWN;
    }
  }
  return 0;
}

/* Tab completes after "/" at the start or an "@word" under the cursor. */
static int wants_completion(const tui_t *t) {
  if (t->in_len && tui_slash_prefix_ok(t->inbuf, t->cur))
    return 1;
  size_t i = t->cur;
  while (i > 0 && t->inbuf[i - 1] != ' ' && t->inbuf[i - 1] != '\n')
    i--;
  return i < t->cur && t->inbuf[i] == '@';
}

static void toggle_plan(tui_t *t) {
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  cfg->plan_mode = !cfg->plan_mode;
  set_status(t, cfg->plan_mode ? "Plan mode: read-only tools, answers with a "
                                 "plan"
                               : "Build mode: all tools");
  draw_status_f(t);
  draw_input_f(t);
}

static int run_action(tui_t *t, int action, int busy);
int run_keys_panel(tui_t *t, int busy, int *quit);
static void insert_newline(tui_t *t);

/* Keys bound to the action whose slash command is "/name", or "". */
static void slash_binding(const tui_t *t, const char *name, char *buf,
                          size_t n) {
  buf[0] = 0;
  for (int a = 1; a < CST_KA_COUNT; a++) {
    const cst_key_action_info_t *in = cst_key_action_info(a);
    if (in && in->slash && strcmp(in->slash + 1, name) == 0) {
      cst_keymap_describe(&t->km, a, buf, n);
      return;
    }
  }
}

/* Ctrl+P: every slash command plus key-only actions, filterable. */
static int run_palette(tui_t *t, int busy, int *quit) {
  static const int extra[] = {CST_KA_MODE,           CST_KA_APPROVAL,
                              CST_KA_TOGGLE_THOUGHT, CST_KA_TOGGLE_TOOL,
                              CST_KA_TODO,           CST_KA_KEYS};
  int ne = (int)(sizeof(extra) / sizeof(extra[0]));
  int nc;
  const slash_cmd_t *tab = slash_table(&nc);
  static char items[96][128];
  int map[96];
  int n = 0;
  char keys[64];
  for (int i = 0; i < ne && n < 96; i++, n++) {
    const cst_key_action_info_t *in = cst_key_action_info(extra[i]);
    cst_keymap_describe(&t->km, extra[i], keys, sizeof(keys));
    char d[64];
    snprintf(d, sizeof(d), "%c%s", toupper((unsigned char)in->desc[0]),
             in->desc + 1);
    snprintf(items[n], sizeof(items[n]), "%-44s %s", d, keys);
    map[n] = -1 - extra[i];
  }
  for (int i = 0; i < nc && n < 96; i++, n++) {
    slash_binding(t, tab[i].name, keys, sizeof(keys));
    char d[64];
    {
      const char *sd = slash_desc_i18n(tab[i].name);
      size_t sfit = utf8_fit_cols(sd, strlen(sd), 26);
      snprintf(d, sizeof(d), "/%-12s %.*s", tab[i].name, (int)sfit, sd);
    }
    snprintf(items[n], sizeof(items[n]), "%-44s %s", d, keys);
    map[n] = i;
  }
  int pick = picker_run(t, cst_tr(CST_STR_PALETTE_TITLE), items, n, -1);
  if (pick < 0)
    return 0;
  if (map[pick] < 0) {
    int rc = run_action(t, -1 - map[pick], busy);
    if (rc == -2)
      *quit = 1;
    return rc;
  }
  const slash_cmd_t *c = &tab[map[pick]];
  char line[64];
  snprintf(line, sizeof(line), "/%s", c->name);
  if (c->args[0] == '<') { /* needs an argument: let the user type it */
    snprintf(line, sizeof(line), "/%s ", c->name);
    input_set(t, line);
    redraw_all(t);
    return 0;
  }
  if (busy) {
    handle_slash(t, line, quit);
    redraw_all(t);
    return *quit ? -2 : 0;
  }
  char *p = xstrdup(line);
  return p ? start_turn(t, p) : 0;
}

/* --- key bindings ---------------------------------------------------------- */

/* Runs "/cmd" the way the palette does; -2 means quit. */
static int run_slash_line(tui_t *t, const char *line, int busy) {
  if (busy) {
    int quit = 0;
    handle_slash(t, line, &quit);
    redraw_all(t);
    return quit ? -2 : 0;
  }
  char *p = xstrdup(line);
  return p ? start_turn(t, p) : 0;
}

static void scroll_log(tui_t *t, int delta) {
  t->log_scroll += delta;
  if (t->log_scroll < 0)
    t->log_scroll = 0;
  draw_log_f(t);
}

static int run_action(tui_t *t, int action, int busy) {
  int quit = 0;
  switch (action) {
  case CST_KA_PALETTE:
    return run_palette(t, busy, &quit) == -2 || quit ? -2 : 0;
  case CST_KA_KEYS:
    return run_keys_panel(t, busy, &quit) == -2 || quit ? -2 : 0;
  case CST_KA_MODE:
    toggle_plan(t);
    return 0;
  case CST_KA_APPROVAL: {
    set_approval(t, (approval_mode(t) + 1) % 3);
    char label[64], msg[160];
    approval_label(t, label, sizeof(label));
    snprintf(msg, sizeof(msg), "approval: %s", label);
    set_status(t, msg);
    redraw_all(t);
    return 0;
  }
  case CST_KA_NEWLINE:
    insert_newline(t);
    return 0;
  case CST_KA_REDRAW:
    clearok(curscr, TRUE);
    redraw_all(t);
    return 0;
  case CST_KA_QUIT:
    return -2;
  case CST_KA_TOGGLE_TOOL:
    toggle_last_tool(t);
    return 0;
  case CST_KA_TOGGLE_THOUGHT:
    toggle_think(t);
    return 0;
  case CST_KA_TODO:
    t->show_todo = !t->show_todo;
    layout(t);
    wtimeout(t->input, 80);
    redraw_all(t);
    return 0;
  case CST_KA_SCROLL_UP:
    scroll_log(t, t->rows / 2);
    return 0;
  case CST_KA_SCROLL_DOWN:
    scroll_log(t, -(t->rows / 2));
    return 0;
  case CST_KA_LINE_UP:
    scroll_log(t, 1);
    return 0;
  case CST_KA_LINE_DOWN:
    scroll_log(t, -1);
    return 0;
  case CST_KA_TOP:
    scroll_log(t, 1 << 28); /* clamped by draw_log */
    return 0;
  case CST_KA_BOTTOM:
    t->log_scroll = 0;
    draw_log_f(t);
    return 0;
  default: {
    const cst_key_action_info_t *in = cst_key_action_info(action);
    if (in && in->slash)
      return run_slash_line(t, in->slash, busy);
    return 0;
  }
  }
}

/* Leader pressed: show what can follow it. */
static void leader_hint(tui_t *t) {
  char msg[sizeof(t->status_msg)], k[32];
  size_t o = (size_t)snprintf(msg, sizeof(msg), "%s ›",
                              cst_key_name(t->km.leader, k, sizeof(k)));
  for (int i = 0; i < t->km.n && o + 1 < sizeof(msg); i++) {
    const cst_binding_t *b = &t->km.b[i];
    if (b->nkeys != 2 || b->keys[0] != t->km.leader)
      continue;
    const cst_key_action_info_t *in = cst_key_action_info(b->action);
    int w = snprintf(msg + o, sizeof(msg) - o, " %s %s",
                     cst_key_name(b->keys[1], k, sizeof(k)), in->name);
    if (w < 0 || (size_t)w >= sizeof(msg) - o)
      break;
    o += (size_t)w;
  }
  set_status(t, msg);
  draw_status_f(t);
}

/* 1 = handled, 0 = not bound (fall through to editing keys), -2 = quit. */
static int key_dispatch(tui_t *t, int code, int busy) {
  if (code <= 0)
    return 0;
  if (t->leader_pending && since_ms(&t->leader_at) > 3000)
    t->leader_pending = 0;
  int action = 0;
  if (t->leader_pending) {
    int seq[2] = {t->km.leader, code};
    t->leader_pending = 0;
    status_idle(t);
    if (code == 27) {
      draw_status_f(t);
      return 1;
    }
    if (cst_keymap_lookup(&t->km, seq, 2, &action) == CST_KM_MATCH)
      return run_action(t, action, busy) == -2 ? -2 : 1;
    char a[32], b[32], msg[96];
    snprintf(msg, sizeof(msg), "no shortcut for %s %s",
             cst_key_name(seq[0], a, sizeof(a)),
             cst_key_name(code, b, sizeof(b)));
    set_status(t, msg);
    draw_status_f(t);
    return 1;
  }
  /* Reserved: Enter, Ctrl+C, Ctrl+D, Esc; plain typing. */
  if (code == 13 || code == 10 || code == 3 || code == 4 || code == 27)
    return 0;
  if (code >= 32 && code < CST_KEY_SPECIAL && code != 127)
    return 0;
  /* Completion popup keys win over bindings. */
  if (code == 9 && (t->comp_n > 0 || wants_completion(t)))
    return 0;
  if (t->comp_n > 0 &&
      (code == CST_K_BTAB || code == CST_K_UP || code == CST_K_DOWN))
    return 0;
  int seq[1] = {code};
  int r = cst_keymap_lookup(&t->km, seq, 1, &action);
  if (r == CST_KM_MATCH)
    return run_action(t, action, busy) == -2 ? -2 : 1;
  if (r == CST_KM_PREFIX) {
    t->leader_pending = 1;
    clock_gettime(CLOCK_MONOTONIC, &t->leader_at);
    leader_hint(t);
    return 1;
  }
  return 0;
}

/* /keys and F1: every action with its keys; picking one runs it. */
int run_keys_panel(tui_t *t, int busy, int *quit) {
  static char items[CST_KA_COUNT + 16][128];
  int map[CST_KA_COUNT + 16];
  int n = 0;
  static const char *const GROUPS[] = {"General", "View", "Session", "Model",
                                       "Agents"};
  for (size_t g = 0; g < sizeof(GROUPS) / sizeof(GROUPS[0]); g++) {
    for (int a = 1; a < CST_KA_COUNT; a++) {
      const cst_key_action_info_t *in = cst_key_action_info(a);
      if (!in || strcmp(in->group, GROUPS[g]) != 0)
        continue;
      char keys[64];
      cst_keymap_describe(&t->km, a, keys, sizeof(keys));
      int user = 0;
      for (int i = 0; i < t->km.n; i++)
        if (t->km.b[i].action == a && t->km.b[i].user)
          user = 1;
      snprintf(items[n], sizeof(items[n]), "%-8s %-36s %s%s", in->group,
               in->desc, keys[0] ? keys : "(unbound)", user ? "  *" : "");
      map[n++] = a;
    }
  }
  static const char *const FIXED[] = {
      "Edit     send                                 enter",
      "Edit     cancel the turn / close popups       esc",
      "Edit     clear input, twice to quit           ctrl+c",
      "Edit     quit on an empty prompt              ctrl+d",
      "Edit     new line (kitty keyboard terminals)  shift+enter ctrl+enter",
      "Edit     move by char / word / line           ← → ctrl+← → alt+b alt+f ctrl+a ctrl+e",
      "Edit     delete word back / forward           ctrl+w alt+backspace ctrl+backspace ctrl+del",
      "Edit     delete to start / to end             ctrl+u ctrl+k",
      "Edit     prompt history                       ↑ ↓",
  };
  for (size_t i = 0; i < sizeof(FIXED) / sizeof(FIXED[0]); i++) {
    snprintf(items[n], sizeof(items[n]), "%s", FIXED[i]);
    map[n++] = 0;
  }
  char conf[512];
  if (cst_keymap_conflicts(&t->km, conf, sizeof(conf)) > 0)
    { char kc[4096]; cst_trf(CST_STR_KEY_CONFLICTS_FMT, kc, sizeof(kc), conf); push_system_line(t, "%s", kc); }
  int pick = picker_run(t, "Keys  (* = keybinds.json)", items, n, -1);
  if (pick < 0 || map[pick] == 0)
    return 0;
  int rc = run_action(t, map[pick], busy);
  if (rc == -2)
    *quit = 1;
  return rc;
}

#ifdef NCURSES_VERSION
static int g_k_alt_up, g_k_alt_down, g_k_ctrl_home, g_k_ctrl_end,
    g_k_ctrl_up, g_k_ctrl_down, g_k_ctrl_left, g_k_ctrl_right, g_k_alt_left,
    g_k_alt_right, g_k_ctrl_dc, g_k_alt_dc;

/* The terminfo key, else the xterm sequence bound to our own code `own`. */
static int ext_key(const char *cap, const char *xterm, int own) {
  char *s = tigetstr(cap);
  int k = s && s != (char *)-1 ? key_defined(s) : 0;
  if (k > 0)
    return k;
#ifndef _WIN32
  k = key_defined(xterm);
  if (k > 0)
    return k;
  if (k == 0 && define_key(xterm, own) == OK)
    return own;
#else
  (void)xterm, (void)own;
#endif
  return 0;
}
#endif

#if defined(NCURSES_VERSION) && !defined(_WIN32)
/* Terminfo lists one form per key, but terminals disagree: cursor keys come
 * as CSI or SS3 whatever DECCKM says (tmux, mosh, a wrong TERM), Home/End as
 * CSI H, SS3 H or CSI 1~/7~. Unknown forms would be read as Esc + text. */
static void vt_keys_init(void) {
  static const struct {
    const char *seq;
    int key;
  } K[] = {
      {"\033[A", KEY_UP},     {"\033OA", KEY_UP},     {"\033[B", KEY_DOWN},
      {"\033OB", KEY_DOWN},   {"\033[C", KEY_RIGHT},  {"\033OC", KEY_RIGHT},
      {"\033[D", KEY_LEFT},   {"\033OD", KEY_LEFT},   {"\033[H", KEY_HOME},
      {"\033OH", KEY_HOME},   {"\033[1~", KEY_HOME},  {"\033[7~", KEY_HOME},
      {"\033[F", KEY_END},    {"\033OF", KEY_END},    {"\033[4~", KEY_END},
      {"\033[8~", KEY_END},   {"\033[2~", KEY_IC},    {"\033[3~", KEY_DC},
      {"\033[5~", KEY_PPAGE}, {"\033[6~", KEY_NPAGE}, {"\033[Z", KEY_BTAB},
      {"\033[1;2A", KEY_SR},  {"\033[1;2B", KEY_SF},  {"\033[1;2C", KEY_SRIGHT},
      {"\033[1;2D", KEY_SLEFT},
  };
  for (size_t i = 0; i < sizeof(K) / sizeof(K[0]); i++)
    if (key_defined(K[i].seq) == 0)
      define_key(K[i].seq, K[i].key);
}
#endif

static void keys_init(void) {
#ifdef NCURSES_VERSION
  int own = KEY_OWN_BASE + 4; /* up to KEY_KITTY_BASE - 1 */
  g_k_alt_up = ext_key("kUP3", "\033[1;3A", own++);
  g_k_alt_down = ext_key("kDN3", "\033[1;3B", own++);
  g_k_ctrl_home = ext_key("kHOM5", "\033[1;5H", own++);
  g_k_ctrl_end = ext_key("kEND5", "\033[1;5F", own++);
  g_k_ctrl_up = ext_key("kUP5", "\033[1;5A", own++);
  g_k_ctrl_down = ext_key("kDN5", "\033[1;5B", own++);
  g_k_ctrl_left = ext_key("kLFT5", "\033[1;5D", own++);
  g_k_ctrl_right = ext_key("kRIT5", "\033[1;5C", own++);
  g_k_alt_left = ext_key("kLFT3", "\033[1;3D", own++);
  g_k_alt_right = ext_key("kRIT3", "\033[1;3C", own++);
  g_k_ctrl_dc = ext_key("kDC5", "\033[3;5~", own++);
  g_k_alt_dc = ext_key("kDC3", "\033[3;3~", own++);
#endif
}

/* ctrl/alt+left/right move by word, ctrl/alt+delete deletes the next word. */
static int word_key(int k, int *dir) {
#ifdef NCURSES_VERSION
  if (k && (k == g_k_ctrl_left || k == g_k_alt_left))
    return *dir = -1, 1;
  if (k && (k == g_k_ctrl_right || k == g_k_alt_right))
    return *dir = 1, 1;
  if (k && (k == g_k_ctrl_dc || k == g_k_alt_dc))
    return *dir = 0, 1;
#else
  (void)k, (void)dir;
#endif
  return 0;
}

/* ncurses event → cst_keymap code (0 for events that are not keys). */
static int tui_key_code(int rc, wint_t wch) {
  if (rc != KEY_CODE_YES)
    return (int)wch;
  int k = (int)wch;
  switch (k) {
  case KEY_UP:
    return CST_K_UP;
  case KEY_DOWN:
    return CST_K_DOWN;
  case KEY_LEFT:
    return CST_K_LEFT;
  case KEY_RIGHT:
    return CST_K_RIGHT;
  case KEY_HOME:
    return CST_K_HOME;
  case KEY_END:
    return CST_K_END;
  case KEY_PPAGE:
    return CST_K_PGUP;
  case KEY_NPAGE:
    return CST_K_PGDN;
  case KEY_BTAB:
    return CST_K_BTAB;
  case KEY_DC:
    return CST_K_DEL;
  case KEY_IC:
    return CST_K_INS;
  case KEY_ENTER:
    return 13;
  case KEY_BACKSPACE:
    return 127;
  default:
    break;
  }
  if (k >= KEY_F(1) && k <= KEY_F(12))
    return CST_K_F1 + (k - KEY_F(1));
#ifdef NCURSES_VERSION
  if (k && k == g_k_alt_up)
    return CST_K_ALT_UP;
  if (k && k == g_k_alt_down)
    return CST_K_ALT_DOWN;
  if (k && k == g_k_ctrl_home)
    return CST_K_CTRL_HOME;
  if (k && k == g_k_ctrl_end)
    return CST_K_CTRL_END;
  if (k && k == g_k_ctrl_up)
    return CST_K_CTRL_UP;
  if (k && k == g_k_ctrl_down)
    return CST_K_CTRL_DOWN;
#endif
  return 0;
}

/* --- modal key loops ------------------------------------------------------ */

static void perm_answer(tui_t *t, int ans) {
  tui_lock(t);
  t->perm_ans = ans;
  tui_unlock(t);
}

static void run_perm_modal(tui_t *t) {
  wtimeout(t->input, -1);
  curs_set(0);
  for (;;) {
    draw_perm_modal(t);
    draw_status_f(t);
    wint_t wch = 0;
    int rc = tui_wget_wch(t->input, &wch);
    if (rc == ERR)
      continue;
    if (rc == KEY_CODE_YES) {
      int h = getmaxy(t->logw);
      if (wch == KEY_RESIZE) {
        clearok(curscr, TRUE);
        layout(t);
        if (t->input)
          wtimeout(t->input, -1);
        redraw_all(t);
      }
      else if (wch == KEY_UP)
        t->perm_scroll--;
      else if (wch == KEY_DOWN)
        t->perm_scroll++;
      else if (wch == KEY_PPAGE)
        t->perm_scroll -= h / 2;
      else if (wch == KEY_NPAGE)
        t->perm_scroll += h / 2;
      else if (wch == KEY_ENTER) {
        perm_answer(t, CST_PERM_ONCE);
        break;
      }
      continue;
    }
    if (wch == L'y' || wch == L'Y' || wch == 10 || wch == 13) {
      perm_answer(t, CST_PERM_ONCE);
      break;
    }
    if (wch == L'n' || wch == L'N' || wch == 27) {
      perm_answer(t, CST_PERM_DENY);
      break;
    }
    if (wch == 3) { /* Ctrl+C: deny and stop the turn */
      perm_answer(t, CST_PERM_DENY);
      request_cancel_ui(t);
      break;
    }
    if ((wch == L'a' || wch == L'A') && !t->perm_sandbox) {
      perm_answer(t, CST_PERM_ALWAYS_TOOL);
      break;
    }
    if ((wch == L'p' || wch == L'P') && t->perm_prefix[0]) {
      perm_answer(t, CST_PERM_ALWAYS_PREFIX);
      break;
    }
  }
  curs_set(1);
  wtimeout(t->input, 80);
  /* Modal werase'd logw; fingerprints would skip repaint of dirty lastchar. */
  t->paint_force = 1;
  redraw_all(t);
}

static void ask_finish(tui_t *t, int rc) {
  tui_lock(t);
  if (rc == 0 && !t->ask_buf[0] && t->ask_nopts)
    snprintf(t->ask_buf, sizeof(t->ask_buf), "%s", t->ask_opts[t->ask_sel]);
  t->ask_rc = rc;
  t->ask_done = 1;
  tui_unlock(t);
}

static void run_ask_modal(tui_t *t) {
  wtimeout(t->input, -1);
  curs_set(0);
  for (;;) {
    draw_ask_modal(t);
    wint_t wch = 0;
    int rc = tui_wget_wch(t->input, &wch);
    if (rc == ERR)
      continue;
    if (rc == KEY_CODE_YES) {
      if (wch == KEY_RESIZE) {
        clearok(curscr, TRUE);
        layout(t);
        if (t->input)
          wtimeout(t->input, -1);
        redraw_all(t);
      }
      else if (wch == KEY_UP && t->ask_sel > 0)
        t->ask_sel--;
      else if (wch == KEY_DOWN && t->ask_sel + 1 < t->ask_nopts)
        t->ask_sel++;
      else if (wch == KEY_BACKSPACE) {
        size_t n = strlen(t->ask_buf);
        t->ask_buf[n - utf8_prev_len(t->ask_buf, n)] = 0;
      } else if (wch == KEY_ENTER && (t->ask_buf[0] || t->ask_nopts)) {
        ask_finish(t, 0);
        break;
      }
      continue;
    }
    if (wch == 27 || wch == 3) {
      ask_finish(t, -1);
      break;
    }
    if (wch == 10 || wch == 13) {
      if (t->ask_buf[0] || t->ask_nopts) {
        ask_finish(t, 0);
        break;
      }
      continue;
    }
    if (wch == 127 || wch == 8) {
      size_t n = strlen(t->ask_buf);
      t->ask_buf[n - utf8_prev_len(t->ask_buf, n)] = 0;
      continue;
    }
    if (!t->ask_buf[0] && wch >= L'1' && wch <= L'9' &&
        (int)(wch - L'1') < t->ask_nopts) {
      t->ask_sel = (int)(wch - L'1');
      ask_finish(t, 0);
      break;
    }
    if (iswprint(wch)) {
          char mb[8];
          int k = os_utf8_encode((unsigned long)(wchar_t)wch, mb);
          size_t n = strlen(t->ask_buf);
          if (k > 0 && n + (size_t)k + 1 < sizeof(t->ask_buf)) {
            memcpy(t->ask_buf + n, mb, (size_t)k);
            t->ask_buf[n + k] = 0;
          }
    }
  }
  curs_set(1);
  wtimeout(t->input, 80);
  /* Modal werase'd logw; fingerprints would skip repaint of dirty lastchar. */
  t->paint_force = 1;
  redraw_all(t);
}

/* --- main loop ------------------------------------------------------------ */

static void tui_free(tui_t *t) {
  queue_free_all(t);
  for (int i = 0; i < t->prompt_hist_n; i++)
    free(t->prompt_hist[i]);
  free(t->hist_draft);
  for (int i = 0; i < t->nfiles; i++)
    free(t->files[i]);
  free(t->files);
  free(t->todo);
  free(t->pending_prompt);
  free(t->perm_preview);
  live_end_cleanup(t);
  cst_side_ask_discard(&t->side_ask);
  cst_buf_free(&t->ask_hist);
  cst_buf_free(&t->ask_live);
  free_windows(t);
  free(t->row_blk);
  free(t->paint_fp);
  blocks_free(&t->hist);
  dlines_free(&t->live_dl);
  dlines_free(&t->disp_dl);
  pthread_mutex_destroy(&t->mu);
}

/* Redraw after an edit; the transcript only when the popup changed. */
static void after_edit(tui_t *t) {
  layout_maybe_grow_input(t);
  if (t->comp_n || t->comp_drawn) {
    draw_log_f(t);
    draw_input_f(t);
  }
}

static void insert_newline(tui_t *t) {
  input_put_byte(t, '\n');
  layout_maybe_grow_input(t);
}

/* Paste mode: keep newlines/tabs literally; redraw once at the end. */
#ifdef _WIN32
static int win_key_pending(void) {
  INPUT_RECORD rec[32];
  DWORD n = 0;
  HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
  if (!PeekConsoleInputW(h, rec, 32, &n))
    return 0;
  for (DWORD i = 0; i < n; i++)
    if (rec[i].EventType == KEY_EVENT && rec[i].Event.KeyEvent.bKeyDown &&
        rec[i].Event.KeyEvent.uChar.UnicodeChar)
      return 1;
  return 0;
}
#endif

static int tui_editable_wch(wint_t wch) {
  return cst_editable_cp((unsigned long)wch);
}

static size_t ask_next_len(const tui_t *t, size_t at) {
  if (at >= t->ask_in_len)
    return 0;
  size_t i = at + 1;
  while (i < t->ask_in_len && ((unsigned char)t->ask_inbuf[i] & 0xC0) == 0x80)
    i++;
  return i - at;
}

static int ask_insert_bytes(tui_t *t, const char *p, size_t n) {
  if (!n)
    return 0;
  if (t->ask_in_len + n >= INPUT_CAP)
    return -1;
  memmove(t->ask_inbuf + t->ask_cur + n, t->ask_inbuf + t->ask_cur,
          t->ask_in_len - t->ask_cur + 1);
  memcpy(t->ask_inbuf + t->ask_cur, p, n);
  t->ask_cur += n;
  t->ask_in_len += n;
  return 0;
}

static void ask_erase_range(tui_t *t, size_t from, size_t to) {
  if (to > t->ask_in_len)
    to = t->ask_in_len;
  if (from >= to)
    return;
  memmove(t->ask_inbuf + from, t->ask_inbuf + to, t->ask_in_len - to + 1);
  t->ask_in_len -= to - from;
  if (t->ask_cur >= to)
    t->ask_cur -= to - from;
  else if (t->ask_cur > from)
    t->ask_cur = from;
}

static size_t ask_word_left(const tui_t *t, size_t at) {
  while (at > 0 && !is_word((unsigned char)t->ask_inbuf[at - 1]))
    at--;
  while (at > 0 && is_word((unsigned char)t->ask_inbuf[at - 1]))
    at--;
  return at;
}

static size_t ask_word_right(const tui_t *t, size_t at) {
  while (at < t->ask_in_len && !is_word((unsigned char)t->ask_inbuf[at]))
    at++;
  while (at < t->ask_in_len && is_word((unsigned char)t->ask_inbuf[at]))
    at++;
  return at;
}

static void paste_insert_main(tui_t *t, const char *p, size_t n) {
  if (!n)
    return;
  if (t->in_len + n >= INPUT_CAP) {
    t->paste_truncated = 1;
    return;
  }
  input_insert(t, p, n);
}

static void paste_insert_ask(tui_t *t, const char *p, size_t n) {
  if (!n)
    return;
  if (ask_insert_bytes(t, p, n) != 0)
    t->paste_truncated = 1;
}

static void paste_char(tui_t *t, wint_t wch) {
  if (t->paste_side && t->side_focus && t->show_side_ask) {
    if (wch == 13) {
      paste_insert_ask(t, " ", 1);
      t->paste_cr = 1;
      return;
    }
    if (wch == 10) {
      if (!t->paste_cr)
        paste_insert_ask(t, " ", 1);
      t->paste_cr = 0;
      return;
    }
    t->paste_cr = 0;
    if (wch == L'\t') {
      paste_insert_ask(t, " ", 1);
      return;
    }
    if (!tui_editable_wch(wch))
      return;
    char mb[8];
    int k = os_utf8_encode((unsigned long)(wchar_t)wch, mb);
    if (k > 0)
      paste_insert_ask(t, mb, (size_t)k);
    return;
  }
  if (wch == 13) {
    paste_insert_main(t, "\n", 1);
    t->paste_cr = 1;
    return;
  }
  if (wch == 10) {
    if (!t->paste_cr)
      paste_insert_main(t, "\n", 1);
    t->paste_cr = 0;
    return;
  }
  t->paste_cr = 0;
  if (wch == L'\t') {
    paste_insert_main(t, "    ", 4);
    return;
  }
  if (!tui_editable_wch(wch))
    return;
  char mb[8];
  int k = os_utf8_encode((unsigned long)(wchar_t)wch, mb);
  if (k > 0)
    paste_insert_main(t, mb, (size_t)k);
}

/* Paste clipboard text into the single-line 旁问 composer; line breaks fold
 * to spaces and the shared cleaner strips control bytes. */
static void side_ask_paste_text(tui_t *t, const char *text, size_t n) {
  size_t avail =
      t->ask_in_len < INPUT_CAP - 1 ? INPUT_CAP - 1 - t->ask_in_len : 0;
  if (avail == 0) {
    set_status(t, "旁问输入已满，无法粘贴");
    draw_status_f(t);
    return;
  }
  size_t out_cap = avail + 1;
  if (n <= ((size_t)-1 - 2) / 4) {
    size_t want = n * 4 + 2;
    if (want < out_cap)
      out_cap = want;
  }
  char *buf = malloc(out_cap);
  if (!buf) {
    set_status(t, "Out of memory");
    draw_status_f(t);
    return;
  }
  int tr = 0;
  size_t cn = cst_clean_paste_text(text, n, 1, buf, out_cap, &tr);
  if (cn > 0 && ask_insert_bytes(t, buf, cn) != 0)
    tr = 1;
  free(buf);
  if (tr)
    set_status(t, "旁问粘贴内容过长，已截断");
  else if (cn > 0)
    set_status(t, "已粘贴剪贴板文本到旁问");
  else
    set_status(t, "剪贴板里没有可粘贴的文本");
  draw_ask_pane_f(t);
  draw_status_f(t);
}

static void side_ask_clipboard_paste(tui_t *t) {
  char err[256] = "";
  char *img = NULL;
  size_t ilen = 0;
  if (cst_clipboard_image(&img, &ilen, err, sizeof(err)) == 0) {
    free(img);
    set_status(t, "剪贴板里是图片：按 Tab 切回主输入后再按 Ctrl+V 附加");
    draw_ask_pane_f(t);
    draw_status_f(t);
    return;
  }
  if (strstr(err, "no image on the clipboard") == NULL) {
    char msg[320];
    snprintf(msg, sizeof(msg), "剪贴板错误：%s",
             err[0] ? err : "无法读取剪贴板");
    set_status(t, msg);
    draw_ask_pane_f(t);
    draw_status_f(t);
    return;
  }
  char terr[256] = "";
  char *text = NULL;
  size_t tn = 0;
  if (cst_clipboard_text(&text, &tn, terr, sizeof(terr)) != 0) {
    if (strstr(terr, "no text on the clipboard") != NULL) {
      set_status(t, "剪贴板里没有可粘贴的图片或文本");
    } else {
      char msg[320];
      snprintf(msg, sizeof(msg), "剪贴板错误：%s",
               terr[0] ? terr : "无法读取剪贴板");
      set_status(t, msg);
    }
    draw_ask_pane_f(t);
    draw_status_f(t);
    return;
  }
  side_ask_paste_text(t, text, tn);
  free(text);
}

int cst_tui_run(cst_agent_t *agent) {
#ifdef _WIN32
  setlocale(LC_ALL, ".UTF-8");
#else
  if (!setlocale(LC_ALL, ""))
    setlocale(LC_ALL, "C.UTF-8");
#endif
#ifndef _WIN32
  if (!getenv("ESCDELAY"))
    setenv("ESCDELAY", "25", 0);
#endif

#ifdef _WIN32
  win_console_font(1);
#endif
  initscr();
#ifdef _WIN32
  idcok(stdscr, FALSE);
#endif
  raw(); /* Ctrl+C/Ctrl+Z reach us as keys instead of signals */
  noecho();
  keypad(stdscr, TRUE);
  curs_set(1);
  theme_init();
#if defined(NCURSES_VERSION) && !defined(_WIN32)
  /* the Windows console driver reads key events, not VT sequences */
  define_key("\033[200~", KEY_PASTE_BEGIN);
  define_key("\033[201~", KEY_PASTE_END);
  vt_keys_init();
  printf("\033[?2004h");
  fflush(stdout);
  kitty_init();
#endif

  tui_t t;
  memset(&t, 0, sizeof(t));
  t.agent = agent;
  t.think_idx = -1;
  t.last_tool_idx = -1;
  t.focus_think_idx = -1;
  t.hist_browse = -1;
  t.show_todo = 1;
  t.show_side = 1; /* Seat Deck; narrow terminals auto-hide in layout() */
  {
    const char *mo = hermit_getenv("ASCII_MOTION");
    t.motion_on = !(mo && mo[0] == '0');
  }
  {
    cst_settings_t st;
    cst_settings_load(&st);
    t.show_thinking = st.show_thinking;
    cst_i18n_init(st.lang);
  }
  keys_init();
  char key_err[256] = "";
  cst_keymap_load(&t.km, key_err, sizeof(key_err));
  t.mouse_on = 1;
  {
    int sk = cst_sandbox_probe();
    t.sandbox_name = sk == CST_SANDBOX_NONE ? "rules" : cst_sandbox_name(sk);
  }
  t.tip = cst_tr((cst_str_t)(CST_STR_TIP_0 + (int)((unsigned)time(NULL) % 11u)));
  where_label(cst_agent_config(agent)->workspace_root, t.where,
              sizeof(t.where));
  pthread_mutexattr_t ma;
  pthread_mutexattr_init(&ma);
  /* Recursive: a draw path may be reached from code that already holds the
   * lock (the /details toggle, the modals), and re-entering the same mutex
   * must not deadlock. */
  pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&t.mu, &ma);
  pthread_mutexattr_destroy(&ma);
  blocks_init(&t.hist);
  if (!t.hist.items) {
    endwin();
    return -1;
  }

  refresh_title(&t);
  refresh_todo(&t);
  layout(&t);
  t.need_layout = 0;
  reload_hist_from_session(&t);
  status_idle(&t);
  if (key_err[0])
    set_status(&t, key_err);
  redraw_all(&t);
  wtimeout(t.input, 80);

  cst_agent_config_t *cfg = cst_agent_config_mut(agent);
  cst_settings_t first;
  if (!cfg->api_key[0] && cst_settings_load(&first) != 0) {
    int ignore = 0;
    cmd_provider(&t, NULL, &ignore);
  }
  if (!cfg->api_key[0]) {
    char key[512];
    if (obtain_key(&t, cfg->provider, key, sizeof(key), 0) == 0)
      snprintf(cfg->api_key, sizeof(cfg->api_key), "%s", key);
    else
      push_system_line(&t, "No API key for %s yet — /key to enter one, or "
                           "/provider to switch",
                       cfg->provider);
    memset(key, 0, sizeof(key));
  }
  cst_settings_remember(cfg);
  if (am_models(cfg->provider, NULL, 0) < 0)
    start_probe(&t);
  redraw_all(&t);

  for (;;) {
    /* Read the flag under the same mutex the probe thread sets it with: a
     * bare volatile read is still a data race (and the compiler may not
     * order it against the state it guards). */
    int am_changed;
    pthread_mutex_lock(&g_am_mu);
    am_changed = g_am_changed;
    g_am_changed = 0;
    pthread_mutex_unlock(&g_am_mu);
    if (am_changed) {
      am_check_model(&t);
      draw_status_f(&t);
    }
    tui_lock(&t);
    int dirty = t.dirty;
    int turn_done = t.turn_done;
    int turn_rc = t.turn_rc;
    char turn_err[512];
    snprintf(turn_err, sizeof(turn_err), "%s", t.turn_err);
    int perm_ask = t.perm_ask && t.perm_ans < 0;
    int ask = t.ask_pending && !t.ask_done;
    int busy = t.busy;
    int relayout = t.need_layout;
    t.need_layout = 0;
    t.dirty = 0;
    if (turn_done)
      t.turn_done = 0;
    tui_unlock(&t);

    if (drain_job_completions(&t))
      dirty = 1;

    if (relayout) {
      /* layout reads t->todo / recreates windows — same lock as on_todo. */
      tui_lock(&t);
      layout(&t);
      tui_unlock(&t);
      wtimeout(t.input, 80);
      if (t.ask_input)
        wtimeout(t.ask_input, 80);
      dirty = 1;
    }
    if (busy) {
      tui_lock(&t);
      if (t.as_live) {
        if (live_drip(&t))
          dirty = 1;
        else if (t.md_rendered != t.md_shown &&
                 ms_since(&t.md_render_at) >= LIVE_RENDER_MS) {
          live_render(&t);
          dirty = 1;
        }
      }
      if (t.think_timing && t.think_idx >= 0 && t.think_idx < t.hist.n) {
        char title[64];
        snprintf(title, sizeof(title), "Thinking… %.1fs",
                 (double)ms_since(&t.think_t0) / 1000.0);
        block_set_title(&t.hist.items[t.think_idx], title);
        dirty = 1;
      }
      tui_unlock(&t);
    }
    tui_lock(&t);
    if (t.ask_dirty) {
      t.ask_dirty = 0;
      dirty = 1;
    }
    tui_unlock(&t);
    if (dirty)
      redraw_all(&t);
    if (busy) {
      t.spin++;
      draw_status_f(&t);
      if (t.motion_on && t.as_live)
        draw_log_f(&t); /* animate stream frontier glitch */
      if (t.motion_on && t.side)
        draw_side_f(&t);
      draw_input_f(&t); /* always last — park cursor in the composer */
    }
    if (t.show_side_ask && t.ask_dirty == 0 &&
        (cst_side_ask_busy(t.side_ask) || t.side_focus))
      draw_ask_pane_f(&t);

    if (turn_done) {
      if (turn_rc != 0) {
        push_system_line(&t, "Error: %s", turn_err[0] ? turn_err : "?");
        set_status(&t, turn_err[0] ? turn_err : "turn failed");
      } else {
        status_idle(&t);
      }
      cst_agent_reload_notes(t.agent);
      refresh_title(&t);
      t.log_scroll = 0;
      redraw_all(&t);
      if (try_start_queued(&t) == -2)
        break;
      continue;
    }

    if (perm_ask) {
      run_perm_modal(&t);
      continue;
    }
    if (ask) {
      run_ask_modal(&t);
      continue;
    }

    wint_t wch = 0;
    WINDOW *focus_win =
        (t.side_focus && t.ask_input) ? t.ask_input : t.input;
    int rc = tui_wget_wch(focus_win, &wch);
    if (rc == ERR) {
      /* Idle must restack the transcript: a fingerprint skip after the root
       * erase can leave the middle blank while the side rail keeps painting. */
      if (!busy && !t.home)
        draw_log_f(&t);
      if (!busy && t.motion_on && t.side && !t.home) {
        t.spin++;
        draw_side_f(&t);
      }
      if (!busy && !t.home)
        draw_input_f(&t); /* restore cursor after log/side refresh */
      continue;
    }
    /* Tab toggles main ↔ 旁问 focus when the split is open. */
    if (rc == OK && wch == '\t' && t.show_side_ask && t.ask_input) {
      t.side_focus = !t.side_focus;
      redraw_all(&t);
      continue;
    }
    /* Ctrl+V in the 旁问 composer pastes clipboard text there (or explains
     * that clipboard images must be attached from the main composer). */
    if (rc == OK && wch == 22 && !t.in_paste && t.side_focus &&
        t.show_side_ask) {
      side_ask_clipboard_paste(&t);
      continue;
    }
    if (t.sel_state == SEL_SHOWN &&
        !(rc == KEY_CODE_YES && (wch == KEY_MOUSE || wch == KEY_RESIZE)))
      sel_clear(&t);
#ifdef _WIN32
    /* The console has no bracketed paste: an Enter with more keys already
     * queued is a pasted line break, not a send. */
    if (rc == OK && !t.in_paste && (wch == 10 || wch == 13) &&
        win_key_pending()) {
      paste_char(&t, wch);
      input_changed(&t);
      after_edit(&t);
      draw_input_f(&t);
      continue;
    }
#endif

    if (!t.in_paste &&
        !(rc == KEY_CODE_YES &&
          (wch == KEY_PASTE_BEGIN || wch == KEY_PASTE_END ||
           wch == KEY_RESIZE || wch == KEY_MOUSE))) {
      int code = tui_key_code(rc, wch);
      wint_t nx = 0;
      int nrc = ERR;
      if (code == 27 && !t.leader_pending) {
        /* Alt+key arrives as Esc followed by the key */
        wtimeout(t.input, 30);
        nrc = tui_wget_wch(t.input, &nx);
        wtimeout(t.input, 80);
        if (nrc != ERR) {
          int c2 = tui_key_code(nrc, nx);
          if (c2 == 10)
            c2 = 13;
          code = c2 == CST_K_UP     ? CST_K_ALT_UP
                 : c2 == CST_K_DOWN ? CST_K_ALT_DOWN
                 : c2 > 0           ? (c2 | CST_KEY_ALT)
                                    : 0;
        }
      }
      int kd = key_dispatch(&t, code, busy);
      if (kd == -2)
        goto out;
      if (kd == 1) {
        draw_input_f(&t);
        continue;
      }
      if (nrc == OK) {
        if (t.side_focus && t.show_side_ask) {
          if (nx == L'b')
            t.ask_cur = ask_word_left(&t, t.ask_cur);
          else if (nx == L'f')
            t.ask_cur = ask_word_right(&t, t.ask_cur);
          else if (nx == 127 || nx == 8) {
            size_t wl = ask_word_left(&t, t.ask_cur);
            ask_erase_range(&t, wl, t.ask_cur);
          }
          draw_ask_pane_f(&t);
          continue;
        }
        if (nx == L'b')
          t.cur = word_left(&t, t.cur), draw_input_f(&t);
        else if (nx == L'f')
          t.cur = word_right(&t, t.cur), draw_input_f(&t);
        else if (nx == 127 || nx == 8) {
          input_erase(&t, word_left(&t, t.cur), t.cur);
          layout_maybe_grow_input(&t);
        }
        continue;
      }
      if (nrc == KEY_CODE_YES)
        continue;
      if (code == 27) {
        if (t.side_focus && t.show_side_ask) {
          if (t.ask_in_len) {
            ask_erase_range(&t, 0, t.ask_in_len);
            draw_ask_pane_f(&t);
          }
          continue;
        }
        if (t.comp_n > 0) {
          t.comp_off = 1;
          t.comp_n = 0;
          draw_log_f(&t);
        } else if (busy) {
          request_cancel_ui(&t);
        } else if (t.in_len) {
          input_clear(&t);
          layout_maybe_grow_input(&t);
        }
        continue;
      }
    }

    if (rc == KEY_CODE_YES) {
      if (wch == KEY_PASTE_BEGIN) {
        t.in_paste = 1;
        t.paste_cr = 0;
        t.paste_truncated = 0;
        t.paste_side = (t.side_focus && t.show_side_ask) ? 1 : 0;
        if (!t.paste_side) {
          t.paste_at = t.cur;
          t.paste_len0 = t.in_len;
        }
        continue;
      }
      if (wch == KEY_PASTE_END) {
        t.in_paste = 0;
        if (t.paste_side) {
          t.paste_side = 0;
          if (t.paste_truncated) {
            set_status(&t, "旁问粘贴内容过长，已截断");
            draw_status_f(&t);
          }
          draw_ask_pane_f(&t);
          continue;
        }
        int tr = t.paste_truncated;
        paste_file_paths(&t);
        input_changed(&t);
        after_edit(&t);
        if (tr) {
          push_system_line(&t, "%s", cst_tr(CST_STR_PASTE_TRUNCATED));
          redraw_all(&t);
        }
        continue;
      }
      if (wch == KEY_RESIZE) {
        t.sel_state = SEL_NONE; /* display lines rewrap */
        clearok(curscr, TRUE); /* drop wrapped ghosts from the old screen */
        layout(&t);
        if (t.input)
          wtimeout(t.input, 80);
        redraw_all(&t);
        continue;
      }
      if (wch == KEY_MOUSE) {
        MEVENT evs[MOUSE_RUN_MAX];
        int ne = get_mouse_run(evs, MOUSE_RUN_MAX);
        for (int i = 0; i < ne; i++)
          if (on_mouse(&t, &evs[i], busy) == -2)
            goto out;
        if (ne)
          draw_input_f(&t); /* keep the terminal cursor in the box */
        continue;
      }
      if (t.side_focus && t.show_side_ask) {
        switch (wch) {
        case KEY_LEFT:
          t.ask_cur -= utf8_prev_len(t.ask_inbuf, t.ask_cur);
          break;
        case KEY_RIGHT:
          t.ask_cur += ask_next_len(&t, t.ask_cur);
          break;
        case KEY_HOME:
          t.ask_cur = 0;
          break;
        case KEY_END:
          t.ask_cur = t.ask_in_len;
          break;
        case KEY_BACKSPACE:
          if (t.ask_cur > 0)
            ask_erase_range(&t,
                            t.ask_cur - utf8_prev_len(t.ask_inbuf, t.ask_cur),
                            t.ask_cur);
          break;
        case KEY_DC:
          if (t.ask_cur < t.ask_in_len)
            ask_erase_range(&t, t.ask_cur,
                            t.ask_cur + ask_next_len(&t, t.ask_cur));
          break;
        case KEY_ENTER:
          (void)tui_side_ask_submit(&t);
          redraw_all(&t);
          continue;
        default:
          continue;
        }
        draw_ask_pane_f(&t);
        continue;
      }
      int wdir;
      if (word_key((int)wch, &wdir)) {
        if (wdir < 0)
          t.cur = word_left(&t, t.cur), draw_input_f(&t);
        else if (wdir > 0)
          t.cur = word_right(&t, t.cur), draw_input_f(&t);
        else {
          input_erase(&t, t.cur, word_right(&t, t.cur));
          after_edit(&t);
        }
        continue;
      }
      switch (wch) {
      case KEY_HOME:
        if (t.in_len) {
          t.cur = line_start(&t, t.cur);
          draw_input_f(&t);
        } else {
          t.log_scroll = 1 << 28; /* clamped by draw_log */
          draw_log_f(&t);
        }
        continue;
      case KEY_END:
        if (t.in_len) {
          t.cur = line_end(&t, t.cur);
          draw_input_f(&t);
        } else {
          t.log_scroll = 0;
          draw_log_f(&t);
        }
        continue;
      case KEY_LEFT:
        t.cur -= utf8_prev_len(t.inbuf, t.cur);
        update_completion(&t);
        redraw_all(&t);
        continue;
      case KEY_RIGHT:
        t.cur += next_len(&t, t.cur);
        update_completion(&t);
        redraw_all(&t);
        continue;
      case KEY_UP:
      case KEY_DOWN: {
        int dir = wch == KEY_UP ? -1 : 1;
        if (t.comp_n > 0) {
          t.comp_sel = (t.comp_sel + dir + t.comp_n) % t.comp_n;
          draw_log_f(&t);
          draw_input_f(&t);
          continue;
        }
        if (input_line_move(&t, dir)) {
          draw_input_f(&t);
          continue;
        }
        if (dir < 0) {
          if (t.prompt_hist_n <= 0)
            continue;
          int idx = t.hist_browse;
          if (idx < 0) {
            free(t.hist_draft);
            t.hist_draft = strdup(t.inbuf);
          }
          idx = idx < 0 ? t.prompt_hist_n - 1 : (idx > 0 ? idx - 1 : 0);
          hist_load_into_input(&t, idx);
        } else {
          if (t.hist_browse < 0)
            continue;
          if (t.hist_browse + 1 >= t.prompt_hist_n) {
            input_set(&t, t.hist_draft);
            free(t.hist_draft);
            t.hist_draft = NULL;
          } else {
            hist_load_into_input(&t, t.hist_browse + 1);
          }
        }
        after_edit(&t);
        continue;
      }
      case KEY_BACKSPACE:
        input_erase(&t, t.cur - utf8_prev_len(t.inbuf, t.cur), t.cur);
        after_edit(&t);
        continue;
      case KEY_DC:
        input_erase(&t, t.cur, t.cur + next_len(&t, t.cur));
        after_edit(&t);
        continue;
      case KEY_BTAB:
        if (t.comp_n > 0) {
          t.comp_sel = (t.comp_sel + t.comp_n - 1) % t.comp_n;
          draw_log_f(&t);
          draw_input_f(&t);
        }
        continue;
      case KEY_ENTER:
        break; /* handled with CR below */
      default:
        continue;
      }
      wch = 13;
    }

    if (t.in_paste) {
      paste_char(&t, wch);
      continue;
    }

    /* Enter: accept a completion, otherwise send (main or 旁问). */
    if (wch == 10 || wch == 13) {
      if (t.side_focus && t.show_side_ask) {
        (void)tui_side_ask_submit(&t);
        redraw_all(&t);
        continue;
      }
      if (t.comp_n > 0) {
        int kind = t.comp_kind;
        const slash_cmd_t *c = accept_completion(&t);
        after_edit(&t);
        /* "/he⏎" runs /help; commands that need an argument wait for it */
        if (kind != 1 || !c || c->args[0] == '<')
          continue;
      }
      int st = submit_input(&t, busy);
      if (st == -2)
        break;
      continue;
    }

    /* 旁问 composer editing when the right pane has focus. Every editing
     * key acts on the side buffer; Ctrl+C never clears the main prompt and
     * Ctrl+D never quits from here. */
    if (t.side_focus && t.show_side_ask) {
      int edited = 0;
      if (wch == 127 || wch == 8) {
        if (t.ask_cur > 0) {
          size_t prev = t.ask_cur - utf8_prev_len(t.ask_inbuf, t.ask_cur);
          ask_erase_range(&t, prev, t.ask_cur);
          edited = 1;
        }
      } else if (wch == 3) { /* Ctrl+C: clear the 旁问 draft only */
        if (t.ask_in_len) {
          ask_erase_range(&t, 0, t.ask_in_len);
          edited = 1;
        }
      } else if (wch == 4) { /* Ctrl+D: delete next char, never quit */
        if (t.ask_cur < t.ask_in_len) {
          ask_erase_range(&t, t.ask_cur,
                          t.ask_cur + ask_next_len(&t, t.ask_cur));
          edited = 1;
        }
      } else if (wch == 1) { /* Ctrl+A */
        t.ask_cur = 0;
        edited = 1;
      } else if (wch == 5) { /* Ctrl+E */
        t.ask_cur = t.ask_in_len;
        edited = 1;
      } else if (wch == 2) { /* Ctrl+B */
        t.ask_cur -= utf8_prev_len(t.ask_inbuf, t.ask_cur);
        edited = 1;
      } else if (wch == 6) { /* Ctrl+F */
        t.ask_cur += ask_next_len(&t, t.ask_cur);
        edited = 1;
      } else if (wch == 11) { /* Ctrl+K */
        if (t.ask_cur < t.ask_in_len) {
          ask_erase_range(&t, t.ask_cur, t.ask_in_len);
          edited = 1;
        }
      } else if (wch == 21) { /* Ctrl+U */
        if (t.ask_cur > 0) {
          ask_erase_range(&t, 0, t.ask_cur);
          edited = 1;
        }
      } else if (wch == 23) { /* Ctrl+W */
        if (t.ask_cur > 0) {
          size_t wl = ask_word_left(&t, t.ask_cur);
          ask_erase_range(&t, wl, t.ask_cur);
          edited = 1;
        }
      } else if (wch == 26) {
        /* Ctrl+Z is not job control in raw mode */
      } else if (tui_editable_wch(wch)) {
        char mb[8];
        int k = os_utf8_encode((unsigned long)(wchar_t)wch, mb);
        if (k > 0) {
          if (ask_insert_bytes(&t, mb, (size_t)k) != 0) {
            set_status(&t, "旁问输入已满");
            draw_status_f(&t);
          } else {
            edited = 1;
          }
        }
      }
      if (edited)
        draw_ask_pane_f(&t);
      continue;
    }

    if (wch == 3) { /* Ctrl+C */
      if (busy) {
        request_cancel_ui(&t);
      } else if (t.in_len) {
        input_clear(&t);
        after_edit(&t);
      } else if (t.ctrlc_at.tv_sec && since_ms(&t.ctrlc_at) < 2000) {
        break;
      } else {
        clock_gettime(CLOCK_MONOTONIC, &t.ctrlc_at);
        set_status(&t, "press Ctrl+C again to quit");
        draw_status_f(&t);
      }
      continue;
    }
    if (wch == 4) { /* Ctrl+D on an empty prompt quits */
      if (!busy && t.in_len == 0)
        break;
      input_erase(&t, t.cur, t.cur + next_len(&t, t.cur));
      layout_maybe_grow_input(&t);
      continue;
    }

    switch (wch) {
    case 1: /* Ctrl+A */
      t.cur = line_start(&t, t.cur);
      draw_input_f(&t);
      continue;
    case 5: /* Ctrl+E */
      t.cur = line_end(&t, t.cur);
      draw_input_f(&t);
      continue;
    case 2: /* Ctrl+B */
      t.cur -= utf8_prev_len(t.inbuf, t.cur);
      draw_input_f(&t);
      continue;
    case 6: /* Ctrl+F */
      t.cur += next_len(&t, t.cur);
      draw_input_f(&t);
      continue;
    case 11: /* Ctrl+K */
      input_erase(&t, t.cur, line_end(&t, t.cur) == t.cur && t.cur < t.in_len
                                 ? t.cur + 1
                                 : line_end(&t, t.cur));
      after_edit(&t);
      continue;
    case 21: /* Ctrl+U */
      input_erase(&t, line_start(&t, t.cur), t.cur);
      after_edit(&t);
      continue;
    case 23: /* Ctrl+W */
      input_erase(&t, word_left(&t, t.cur), t.cur);
      after_edit(&t);
      continue;
    case 26: /* Ctrl+Z is not job control in raw mode */
      continue;
    case L'\t':
      if (t.comp_n > 0) {
        accept_completion(&t);
        after_edit(&t);
      } else if (wants_completion(&t)) {
        t.comp_off = 0;
        update_completion(&t);
        draw_log_f(&t);
        draw_input_f(&t);
      }
      continue;
    case 127:
    case 8:
      input_erase(&t, t.cur - utf8_prev_len(t.inbuf, t.cur), t.cur);
      after_edit(&t);
      continue;
    default:
      break;
    }

    if (tui_editable_wch(wch)) {
      input_put_wc(&t, (wchar_t)wch);
      after_edit(&t);
    }
  }
out:
  if (t.busy) {
    cst_agent_request_cancel(t.agent);
    for (int i = 0; i < 50 && t.busy; i++)
      usleep(100000);
  }
  for (int i = 0; i < 20 && g_am_threads > 0; i++)
    usleep(100000); /* let a /models probe finish before curl cleanup */

  tui_free(&t);
#ifdef _WIN32
  if (g_con_in_saved)
    win_console_mouse(0);
  win_console_font(0);
#elif defined(NCURSES_VERSION)
  kitty_restore();
  printf("\033[?1002l\033[?2004l");
  fflush(stdout);
#endif
  endwin();
  return 0;
}
