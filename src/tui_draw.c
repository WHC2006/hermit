/* Transcript rendering: blocks, the streaming assistant ("live") view, the
 * SGR parser, wrapped display lines and the panel/status/input drawing.
 * Split out of tui.c, which keeps the driver (turn worker, keys, main loop). */

#include "tui_internal.h"
#include "cst_i18n.h"

#include "cst_clipboard.h"
#include "cst_realm.h"
#include "cst_peer.h"
#include "cst_version.h"
#include "cst_discover.h"
#include "cst_runtime.h"
#include "cst_textsel.h"
#include "sashidown.h"

#include <stdarg.h>

/* The block currently being flattened, stamped into every dline_t. */
int g_dl_blk = -1;
/* Completion popup anchor (set by the layout pass). */
int g_comp_y0 = -1, g_comp_x0, g_comp_w;

/* --- UTF-8 helpers -------------------------------------------------------- */

size_t utf8_prev_len(const char *s, size_t len) {
  if (len == 0)
    return 0;
  size_t i = len - 1;
  while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80)
    i--;
  return len - i;
}

int utf8_decode(const char *s, size_t avail, wchar_t *wc, size_t *eaten) {
  return cst_utf8_decode(s, avail, wc, eaten);
}

int utf8_width(wchar_t wc) { return cst_utf8_width(wc); }

int utf8_cols(const char *s, size_t n) {
  int cols = 0, join = 0;
  size_t i = 0;
  while (i < n) {
    wchar_t wc;
    size_t eaten;
    utf8_decode(s + i, n - i, &wc, &eaten);
    int w = utf8_width(wc);
    if (wc == 0x200d) {
      join = 1;
      w = 0;
    } else if (join) {
      w = 0; /* the joined half of a ZWJ emoji sequence shares one cell */
      join = 0;
    }
    cols += w;
    i += eaten;
  }
  return cols;
}

size_t utf8_fit_cols(const char *s, size_t n, int max_cols) {
  int cols = 0, join = 0;
  size_t i = 0;
  while (i < n) {
    wchar_t wc;
    size_t eaten;
    utf8_decode(s + i, n - i, &wc, &eaten);
    int w = utf8_width(wc);
    if (wc == 0x200d) {
      join = 1;
      w = 0;
    } else if (join) {
      w = 0;
      join = 0;
    }
    if (cols + w > max_cols)
      break;
    cols += w;
    i += eaten;
  }
  return i;
}

size_t ansi_skip(const char *s, size_t n) { return cst_ansi_skip(s, n); }

char *xstrdup(const char *s) {
  if (!s)
    s = "";
  size_t n = strlen(s);
  char *p = malloc(n + 1);
  if (!p)
    return NULL;
  memcpy(p, s, n + 1);
  return p;
}

char *xstrndup(const char *s, size_t n) {
  char *p = malloc(n + 1);
  if (!p)
    return NULL;
  memcpy(p, s, n);
  p[n] = 0;
  return p;
}
/* --- blocks --------------------------------------------------------------- */

/* Wrapped display lines of a block cache are freed by the flattening code
 * further down; forward-declared because block_clear runs before it. */
void dlines_free(dlines_t *dl);

static void block_clear(block_t *b) {
  if (!b)
    return;
  free(b->title);
  free(b->body);
  free(b->render);
  dlines_free(&b->cache);
  memset(b, 0, sizeof(*b));
}

void blocks_init(blocks_t *bs) {
  bs->items = calloc((size_t)BLOCKS_INIT, sizeof(block_t));
  bs->n = 0;
  bs->cap = bs->items ? BLOCKS_INIT : 0;
}

void blocks_free(blocks_t *bs) {
  if (!bs)
    return;
  for (int i = 0; i < bs->n; i++)
    block_clear(&bs->items[i]);
  free(bs->items);
  bs->items = NULL;
  bs->n = bs->cap = 0;
}

void blocks_clear(blocks_t *bs) {
  for (int i = 0; i < bs->n; i++)
    block_clear(&bs->items[i]);
  bs->n = 0;
}

block_t *blocks_push(blocks_t *bs) {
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

void block_set_title(block_t *b, const char *t) {
  free(b->title);
  b->title = xstrdup(t ? t : "");
  b->rev++;
}

/* Visual column the body ends at, so an appended chunk keeps tab stops in
 * step with what is already on screen. */
static int tail_col(const char *s) {
  if (!s)
    return 0;
  const char *nl = strrchr(s, '\n');
  const char *t = nl ? nl + 1 : s;
  return utf8_cols(t, strlen(t));
}

/* Bodies carry tabs and CRs from tool output; flatten them once here so
 * wrapping, drawing and mouse selection all agree on the columns. */
void block_set_body(block_t *b, const char *s, size_t n) {
  char *flat = NULL;
  if (n && cst_tabs_to_spaces_from(s, n, 0, &flat) != 0)
    flat = NULL;
  free(b->body);
  b->body = flat ? flat : (n ? xstrndup(s, n) : xstrdup(""));
  b->rev++;
}

void block_append_body(block_t *b, const char *s, size_t n) {
  if (!s || !n)
    return;
  char *flat = NULL;
  if (cst_tabs_to_spaces_from(s, n, tail_col(b->body), &flat) != 0)
    flat = NULL;
  const char *src = flat ? flat : s;
  size_t add = flat ? strlen(flat) : n;
  size_t old = b->body ? strlen(b->body) : 0;
  char *nb = add ? realloc(b->body, old + add + 1) : b->body;
  if (add) {
    if (!nb) {
      free(flat);
      return;
    }
    memcpy(nb + old, src, add);
    nb[old + add] = 0;
    b->body = nb;
    b->rev++;
  }
  free(flat);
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

void block_render_assistant(block_t *b) {
  free(b->render);
  b->render = NULL;
  b->rev++;
  if (!b->body || !b->body[0])
    return;
  char *ansi = NULL;
  size_t n = 0;
  if (md_to_ansi_dyn(b->body, strlen(b->body), &ansi, &n) == 0 && ansi) {
    b->render = ansi;
  }
}

void tool_arg_summary(const ctl_tool_call_t *call, char *out,
                             size_t out_sz) {
  static const struct {
    const char *tool, *key;
  } PREFER[] = {{"run_shell", "cmd"},       {"read_file", "path"},
                {"write_file", "path"},     {"edit_file", "path"},
                {"delete_file", "path"},    {"move_file", "from"},
                {"list_dir", "path"},       {"glob", "pattern"},
                {"grep", "pattern"},        {"web_fetch", "url"},
                {"ask_user", "question"},   {"apply_patch", "patch"},
                {"task", "description"},    {"skill", "name"}};
  out[0] = 0;
  if (!call || out_sz == 0)
    return;
  if (strcmp(call->name, "todo_write") == 0) {
    snprintf(out, out_sz, "update task list");
    return;
  }
  const char *prefer = NULL;
  for (size_t i = 0; i < sizeof(PREFER) / sizeof(PREFER[0]); i++)
    if (strcmp(call->name, PREFER[i].tool) == 0)
      prefer = PREFER[i].key;
  int pick = -1;
  for (int i = 0; i < call->nargs; i++)
    if (prefer && strcmp(call->args[i].key, prefer) == 0)
      pick = i;
  if (pick < 0 && call->nargs > 0)
    pick = 0;
  if (pick < 0 || !call->args[pick].value)
    return;
  const char *v = call->args[pick].value;
  size_t len = call->args[pick].value_len ? call->args[pick].value_len
                                          : strlen(v);
  size_t nl = strcspn(v, "\n");
  int cut = len > 80 || nl < len;
  if (nl < len)
    len = nl;
  if (len > 80)
    len = cst_utf8_floor(v, 80);
  snprintf(out, out_sz, "%.*s%s", (int)len, v, cut ? "…" : "");
}

#undef wnoutrefresh
void tui_stage_win(WINDOW *w) {
  if (!w || !newscr)
    return;
  int nr = 0, nc = 0;
  getmaxyx(newscr, nr, nc);
  int by = getbegy(w), bx = getbegx(w);
  if (nr < 1 || nc < 1 || by < 0 || bx < 0 || by >= nr || bx >= nc)
    return;
  wnoutrefresh(w);
}
#define wnoutrefresh(w) tui_stage_win(w)

void tui_lock(tui_t *t) { pthread_mutex_lock(&t->mu); }
void tui_unlock(tui_t *t) { pthread_mutex_unlock(&t->mu); }
void tui_mark_dirty(tui_t *t) { t->dirty = 1; }

void set_status_locked(tui_t *t, const char *msg) {
  snprintf(t->status_msg, sizeof(t->status_msg), "%s", msg ? msg : "");
  tui_mark_dirty(t);
}

void set_status(tui_t *t, const char *msg) {
  tui_lock(t);
  set_status_locked(t, msg);
  tui_unlock(t);
}

/* Empty status_msg means "show ~/path:branch" in the status row. */
void status_idle(tui_t *t) {
  if (t->queue_n > 0)
    snprintf(t->status_msg, sizeof(t->status_msg),
             "%d queued · empty Enter sends the next one", t->queue_n);
  else
    t->status_msg[0] = 0;
}

/* --- live assistant ------------------------------------------------------- */

void live_end_cleanup(tui_t *t) {
  block_clear(&t->live);
  free(t->md_live);
  t->md_live = NULL;
  t->md_len = 0;
  t->md_cap = 0;
  t->md_shown = 0;
  t->md_rendered = 0;
  t->drip_carry = 0;
  free(t->md_prefix_ansi);
  t->md_prefix_ansi = NULL;
  t->md_prefix = 0;
  t->as_live = 0;
}

#define LIVE_PREFIX_MIN (16 * 1024)

static int is_fence_line(const char *s, size_t n) {
  size_t i = 0;
  while (i < n && i < 3 && s[i] == ' ')
    i++;
  return i + 3 <= n && ((s[i] == '`' && s[i + 1] == '`' && s[i + 2] == '`') ||
                        (s[i] == '~' && s[i + 1] == '~' && s[i + 2] == '~'));
}

/* Scans md[from, n): returns whether it ends inside a code fence, and the
 * offset just past the last blank line outside any fence (or from). */
static int md_scan(const char *md, size_t from, size_t n, size_t *stable) {
  int fence = 0;
  *stable = from;
  size_t i = from;
  while (i < n) {
    const char *nl = memchr(md + i, '\n', n - i);
    size_t e = nl ? (size_t)(nl - md) : n;
    if (!nl)
      break; /* the last, unfinished line never counts */
    if (is_fence_line(md + i, e - i))
      fence = !fence;
    else if (!fence && e == i)
      *stable = e + 1;
    i = e + 1;
  }
  if (i < n && is_fence_line(md + i, n - i))
    fence = !fence;
  return fence;
}

static char *md_render_part(const char *md, size_t n, int close_fence) {
  char *src = malloc(n + 6);
  if (!src)
    return NULL;
  memcpy(src, md, n);
  size_t sn = n;
  if (close_fence) {
    memcpy(src + sn, "\n```\n", 5);
    sn += 5;
  }
  src[sn] = 0;
  char *ansi = NULL;
  size_t an = 0;
  if (md_to_ansi_dyn(src, sn, &ansi, &an) != 0)
    ansi = NULL;
  free(src);
  return ansi;
}

/* Markdown → ANSI while streaming: unfinished fences are closed for display,
 * and long replies keep the finished prefix rendered once. Renders only the
 * dripped prefix [0, md_shown). Caller locks. */
void live_render(tui_t *t) {
  if (!t->as_live || !t->md_live || t->md_rendered == t->md_shown)
    return;
  const char *md = t->md_live;
  size_t n = t->md_shown, stable = 0;
  if (n >= LIVE_PREFIX_MIN) {
    md_scan(md, t->md_prefix, n, &stable);
    if (stable > t->md_prefix + 4096) {
      char *pre = md_render_part(md, stable, 0);
      if (pre) {
        free(t->md_prefix_ansi);
        t->md_prefix_ansi = pre;
        t->md_prefix = stable;
      }
    }
  }
  size_t from = t->md_prefix_ansi ? t->md_prefix : 0;
  size_t dummy;
  int fence = md_scan(md, from, n, &dummy);
  char *tail = md_render_part(md + from, n - from, fence);
  if (!tail)
    return;
  free(t->live.render);
  if (from && t->md_prefix_ansi) {
    size_t a = strlen(t->md_prefix_ansi), b = strlen(tail);
    t->live.render = malloc(a + b + 1);
    if (t->live.render) {
      memcpy(t->live.render, t->md_prefix_ansi, a);
      memcpy(t->live.render + a, tail, b + 1);
    }
    free(tail);
  } else {
    t->live.render = tail;
  }
  t->md_rendered = n;
  clock_gettime(CLOCK_MONOTONIC, &t->md_render_at);
}

long ms_since(const struct timespec *a) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (long)(now.tv_sec - a->tv_sec) * 1000 +
         (long)(now.tv_nsec - a->tv_nsec) / 1000000;
}

/* Stream frontier as a decode wave: plasma tip → braille wake → lock flash →
 * plaintext. Returns a malloc'd ANSI copy, or NULL to use the source as-is. */
#define GLITCH_FRONT 42

static unsigned glitch_mix(unsigned x) {
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  return x;
}

static size_t glitch_put(char *out, size_t o, const char *s) {
  size_t n = strlen(s);
  memcpy(out + o, s, n);
  return o + n;
}

static char *glitch_stream_frontier(const char *src, int spin) {
  if (!src || !src[0])
    return NULL;
  size_t n = strlen(src);
  /* SGR wraps + glyph swaps need headroom. */
  char *out = malloc(n + (size_t)GLITCH_FRONT * 24 + 64);
  if (!out)
    return NULL;
  size_t starts[GLITCH_FRONT];
  size_t lens[GLITCH_FRONT];
  int nv = 0;
  size_t i = 0;
  while (i < n) {
    if (src[i] == '\033' && i + 1 < n && src[i + 1] == '[') {
      size_t j = i + 2;
      while (j < n && src[j] != 'm')
        j++;
      i = j < n ? j + 1 : n;
      continue;
    }
    wchar_t wc;
    size_t eaten;
    utf8_decode(src + i, n - i, &wc, &eaten);
    if (eaten == 0)
      break;
    if (wc != L'\n' && wc != L'\r') {
      if (nv < GLITCH_FRONT) {
        starts[nv] = i;
        lens[nv] = eaten;
        nv++;
      } else {
        memmove(starts, starts + 1, (GLITCH_FRONT - 1) * sizeof(starts[0]));
        memmove(lens, lens + 1, (GLITCH_FRONT - 1) * sizeof(lens[0]));
        starts[GLITCH_FRONT - 1] = i;
        lens[GLITCH_FRONT - 1] = eaten;
      }
    }
    i += eaten;
  }
  if (nv < 3) {
    free(out);
    return NULL;
  }

  /* Braille / phosphor — quieter than katakana soup, still cyber. */
  static const char *const uni_plasma[] = {
      "⣿", "⣾", "⣷", "⣯", "⣟", "⡿", "⢿", "⣻", "⣽", "⣾", "⠁", "⠂",
      "⠄", "⡀", "⢀", "⠠", "⠐", "⠈", "░", "▒", "▓"};
  static const char *const uni_wake[] = {
      "·", "˙", "˚", "˳", "⠁", "⠉", "⠋", "⠛", "⠟", "⠿", "∙", "•"};
  static const char *const uni_caret[] = {"▍", "▋", "▌", "▎", "▏", "▎", "▌", "▋"};
  static const char *const asc_plasma[] = {
      "#", "@", "%", "&", "*", "+", "=", "?", "/", "\\", "|", ":",
      "0", "1", "X", "Z", "~", "^", ".", ":", ";"};
  static const char *const asc_wake[] = {
      ".", ":", "-", "~", "*", "+", "o", "x", "=", ";", "`", "'"};
  static const char *const asc_caret[] = {"#", "=", "#", "-", "#", "=", "#", "-"};
  const char *const *plasma = g_ascii ? asc_plasma : uni_plasma;
  const char *const *wake = g_ascii ? asc_wake : uni_wake;
  const char *const *caret = g_ascii ? asc_caret : uni_caret;
  const int nplasma = g_ascii ? (int)(sizeof(asc_plasma) / sizeof(asc_plasma[0]))
                              : (int)(sizeof(uni_plasma) / sizeof(uni_plasma[0]));
  const int nwake = g_ascii ? (int)(sizeof(asc_wake) / sizeof(asc_wake[0]))
                            : (int)(sizeof(uni_wake) / sizeof(uni_wake[0]));
  const int ncaret = g_ascii ? (int)(sizeof(asc_caret) / sizeof(asc_caret[0]))
                             : (int)(sizeof(uni_caret) / sizeof(uni_caret[0]));

  /* Traveling decode crest — sweeps from older wake toward the tip. */
  int wave = (spin * 2) % (nv + 6);

  size_t o = 0;
  size_t cursor = 0;
  for (int v = 0; v < nv; v++) {
    size_t st = starts[v];
    if (st > cursor) {
      memcpy(out + o, src + cursor, st - cursor);
      o += st - cursor;
    }
    int age = nv - 1 - v; /* 0 = newest (tip) */
    unsigned h = glitch_mix((unsigned)spin * 131u + (unsigned)v * 17u +
                            (unsigned)st * 3u);
    int on_wave = (age >= wave - 2 && age <= wave + 1);

    if (age == 0) {
      /* Write head sits ON the tip glyph (never appended after a newline,
       * which would park a lonely block at column 0 of the next row). */
      o = glitch_put(out, o, "\033[1;96m");
      o = glitch_put(out, o, caret[(unsigned)spin % (unsigned)ncaret]);
      o = glitch_put(out, o, "\033[22;39m");
    } else if (age <= 3) {
      /* Plasma just behind the head. */
      const char *g = plasma[(h + (unsigned)spin) % (unsigned)nplasma];
      o = glitch_put(out, o, "\033[1;96m");
      o = glitch_put(out, o, g);
      o = glitch_put(out, o, "\033[22;39m");
    } else if (age <= 18) {
      /* Wake: ghost real text; crest braids phosphor as it sweeps. */
      int dens = 20 - age;
      int hit = on_wave || (int)(h % 16) < dens / 3;
      if (on_wave) {
        const char *g = wake[h % (unsigned)nwake];
        o = glitch_put(out, o, "\033[1;96m");
        o = glitch_put(out, o, g);
        o = glitch_put(out, o, "\033[22;39m");
      } else if (hit && (spin + v) % 4 != 0) {
        const char *g = wake[h % (unsigned)nwake];
        o = glitch_put(out, o, "\033[2;36m");
        o = glitch_put(out, o, g);
        o = glitch_put(out, o, "\033[22;39m");
      } else if (age <= 8 && (spin + age) % 5 == 0) {
        o = glitch_put(out, o, "\033[1;97m");
        memcpy(out + o, src + st, lens[v]);
        o += lens[v];
        o = glitch_put(out, o, "\033[22;39m");
      } else {
        o = glitch_put(out, o, "\033[2m");
        memcpy(out + o, src + st, lens[v]);
        o += lens[v];
        o = glitch_put(out, o, "\033[22m");
      }
    } else if (age <= 22 && (spin + age) % 6 == 0) {
      o = glitch_put(out, o, "\033[1m");
      memcpy(out + o, src + st, lens[v]);
      o += lens[v];
      o = glitch_put(out, o, "\033[22m");
    } else {
      memcpy(out + o, src + st, lens[v]);
      o += lens[v];
    }
    cursor = st + lens[v];
  }
  /* Trailing newlines / SGR after the last glyph stay as-is — caret already
   * sits on the tip character above, so it tracks the text, not col 0. */
  if (cursor < n) {
    memcpy(out + o, src + cursor, n - cursor);
    o += n - cursor;
  }
  out[o] = 0;
  return out;
}

static size_t utf8_codepoints(const char *s, size_t n) {
  size_t i = 0, c = 0;
  while (i < n) {
    wchar_t wc;
    size_t eaten;
    utf8_decode(s + i, n - i, &wc, &eaten);
    if (eaten == 0)
      break;
    i += eaten;
    c++;
  }
  return c;
}

static size_t utf8_advance_n(const char *s, size_t n, size_t max_chars) {
  size_t i = 0, c = 0;
  while (i < n && c < max_chars) {
    wchar_t wc;
    size_t eaten;
    utf8_decode(s + i, n - i, &wc, &eaten);
    if (eaten == 0)
      break;
    i += eaten;
    c++;
  }
  return i;
}

static int isqrt_sz(size_t n) {
  if (n <= 1)
    return (int)n;
  size_t x = n, y = (x + 1) / 2;
  while (y < x) {
    x = y;
    y = (x + n / x) / 2;
  }
  return (int)x;
}

/* Non-linear drip: slow and readable near the tip; accelerates with backlog
 * so a fast model never leaves us many seconds behind. */
static double drip_cps(size_t backlog_chars) {
  if (backlog_chars == 0)
    return 0;
  if (backlog_chars <= 6)
    return 10.0; /* hold the tip so the decode wave is readable */
  if (backlog_chars <= 40)
    return 16.0 + (double)backlog_chars * 0.85;
  /* ~ 22 + 14*sqrt(backlog) */
  double cps = 22.0 + 14.0 * (double)isqrt_sz(backlog_chars);
  if (backlog_chars > 600)
    cps = (double)backlog_chars * 8.0; /* drain hard */
  if (cps > 900.0)
    cps = 900.0;
  return cps;
}

static int live_apply_shown(tui_t *t) {
  free(t->live.body);
  t->live.body = t->md_shown ? xstrndup(t->md_live, t->md_shown) : xstrdup("");
  t->md_rendered = 0; /* force live_render */
  live_render(t);
  return 1;
}

/* Advance md_shown toward md_len. Returns 1 if the display changed. */
int live_drip(tui_t *t) {
  if (!t->as_live || !t->md_live || t->md_shown >= t->md_len)
    return 0;
  long dt = ms_since(&t->drip_at);
  if (dt < 12)
    return 0;
  if (dt > 200)
    dt = 200;
  clock_gettime(CLOCK_MONOTONIC, &t->drip_at);

  size_t backlog =
      utf8_codepoints(t->md_live + t->md_shown, t->md_len - t->md_shown);
  if (backlog == 0) {
    t->md_shown = t->md_len;
    return live_apply_shown(t);
  }
  t->drip_carry += drip_cps(backlog) * ((double)dt / 1000.0);
  size_t want = (size_t)t->drip_carry;
  if (want < 1) {
    if (dt >= 70 && backlog > 0) {
      want = 1; /* guarantee tip motion */
      t->drip_carry = 0;
    } else {
      return 0;
    }
  } else {
    t->drip_carry -= (double)want;
  }
  if (want > backlog)
    want = backlog;
  if (want > 64)
    want = 64; /* hard per-frame cap for readability */
  size_t adv =
      utf8_advance_n(t->md_live + t->md_shown, t->md_len - t->md_shown, want);
  if (adv == 0)
    return 0;
  t->md_shown += adv;
  return live_apply_shown(t);
}

static void live_flush(tui_t *t) {
  if (!t->as_live || !t->md_live)
    return;
  if (t->md_shown >= t->md_len)
    return;
  t->md_shown = t->md_len;
  t->drip_carry = 0;
  (void)live_apply_shown(t);
}

void live_begin(tui_t *t) {
  live_end_cleanup(t);
  t->md_cap = MD_INIT;
  t->md_live = calloc(1, t->md_cap);
  t->md_len = 0;
  t->md_shown = 0;
  t->drip_carry = 0;
  clock_gettime(CLOCK_MONOTONIC, &t->drip_at);
  t->live.kind = BLK_ASSISTANT;
  block_set_title(&t->live, "Assistant");
  t->live.expanded = 1;
  t->as_live = 1;
}

void live_feed(tui_t *t, const char *text, size_t len) {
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
  /* Network buffer only — screen catch-up is live_drip on the UI tick. */
}

void live_seal(tui_t *t) {
  if (!t->as_live)
    return;
  live_flush(t);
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

void collapse_open_think(tui_t *t) {
  if (t->think_idx < 0 || t->think_idx >= t->hist.n)
    return;
  block_t *th = &t->hist.items[t->think_idx];
  if (th->kind != BLK_THINK)
    return;
  if (!t->show_thinking)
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
      snprintf(title, sizeof(title), "Thought: %dms", (int)(sec * 1000));
    else
      snprintf(title, sizeof(title), "Thought: %.1fs", sec);
    t->think_timing = 0;
  } else {
    snprintf(title, sizeof(title), "Thought");
  }
  block_set_title(th, title);
  t->think_idx = -1;
}

/* The card a tool event belongs to. Providers only promise that call ids are
 * unique within one step, and the text protocols here generate them per turn
 * (`call_0`, `call_1_1`), so an id comes back later and must then get its own
 * card instead of steering an older one: only an unfinished card is a
 * candidate.
 *
 * Two cases need adoption: a gateway that opens a call before its id arrives
 * (the card starts id-less and the first event carrying the id claims it),
 * and a text protocol whose `ready` is the first event with an id. With no id
 * at all only `open` makes a card; later phases take the newest id-less card
 * of the same tool. */
int find_tool_block(tui_t *t, const char *id, const char *name, int opening) {
  int named = name && name[0];
  int has_id = id && id[0];
  if (has_id) {
    for (int i = t->hist.n - 1; i >= 0; i--) {
      block_t *b = &t->hist.items[i];
      if (b->kind == BLK_TOOL && !b->finished && strcmp(b->tool_id, id) == 0)
        return i;
    }
  }
  if (!has_id && opening)
    return -1; /* nothing to match on: the caller opens a new card */
  if (has_id) {
    /* Oldest first, so parallel calls pair up in the order they opened. */
    for (int i = 0; i < t->hist.n; i++) {
      block_t *b = &t->hist.items[i];
      if (b->kind != BLK_TOOL || b->finished || b->tool_id[0])
        continue;
      if (named && b->tool_name[0] && strcmp(b->tool_name, name) != 0)
        continue;
      snprintf(b->tool_id, sizeof(b->tool_id), "%s", id);
      return i;
    }
    return -1;
  }
  for (int i = t->hist.n - 1; i >= 0; i--) {
    block_t *b = &t->hist.items[i];
    if (b->kind != BLK_TOOL || b->finished || b->tool_id[0])
      continue;
    if (named && b->tool_name[0] && strcmp(b->tool_name, name) != 0)
      continue;
    return i;
  }
  return -1;
}

/* Marks every card the ended turn owned: nothing will address them again. */
void finish_tool_blocks(tui_t *t) {
  for (int i = 0; i < t->hist.n; i++)
    if (t->hist.items[i].kind == BLK_TOOL)
      t->hist.items[i].finished = 1;
}


/* Strip the "[tool …]" / "result <id> exit=N <n>" header and "end" trailer. */
void tool_result_view(const char *content, const char **body,
                             size_t *len) {
  const char *s = content ? content : "";
  size_t n = strlen(s);
  int framed = strncmp(s, "result ", 7) == 0;
  if (framed || strncmp(s, "[tool ", 6) == 0) {
    const char *nl = strchr(s, '\n');
    if (nl) {
      n -= (size_t)(nl + 1 - s);
      s = nl + 1;
    } else {
      n = 0;
    }
  }
  if (framed && n >= 4 && memcmp(s + n - 4, "\nend", 4) == 0)
    n -= 4;
  else if (framed && n == 3 && memcmp(s, "end", 3) == 0)
    n = 0;
  *body = s;
  *len = n;
}

/* Strip transport noise from tool output before display: HTTP header blocks,
 * wrapper JSON whose payload lives in an "output" or "frags" field, and
 * oversized single-line blobs. Returns a malloc'd string (caller frees), or
 * NULL when the body needs no cleaning. The block's body is left untouched so
 * diff extraction and /export still see the original text. */
char *clean_tool_body(const char *body) {
  if (!body || !body[0])
    return NULL;
  size_t n = strlen(body);
  if (n < 8)
    return NULL;

  /* HTTP response: drop status + headers up to the blank line, keep body. */
  if (strncmp(body, "HTTP/", 5) == 0 || strncmp(body, "HTTP ", 5) == 0) {
    const char *end = body + n;
    const char *p = strchr(body, '\n');
    if (p) {
      p++;
      while (p < end) {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (llen == 0 || (llen == 1 && p[0] == '\r')) {
          p = nl ? nl + 1 : end;
          break;
        }
        if (!nl) {
          p = end;
          break;
        }
        p = nl + 1;
      }
      return xstrndup(p, (size_t)(end - p));
    }
  }

  /* Wrapper JSON from job/shell tools: surface the actual payload only. */
  const char *s = body;
  while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t')
    s++;
  if (*s == '{') {
    cJSON *root = cJSON_ParseWithLength(s, n - (size_t)(s - body));
    if (root) {
      char *res = NULL;
      const cJSON *op = cJSON_GetObjectItemCaseSensitive(root, "output");
      if (cJSON_IsString(op) && op->valuestring && op->valuestring[0])
        res = xstrdup(op->valuestring);
      if (!res) {
        const cJSON *fr = cJSON_GetObjectItemCaseSensitive(root, "frags");
        if (cJSON_IsArray(fr)) {
          cst_buf_t b = {0};
          const cJSON *it = NULL;
          cJSON_ArrayForEach(it, fr) {
            const cJSON *tx = cJSON_GetObjectItemCaseSensitive(it, "text");
            if (cJSON_IsString(tx) && tx->valuestring)
              cst_buf_puts(&b, tx->valuestring);
          }
          if (b.buf)
            res = cst_buf_steal(&b);
          cst_buf_free(&b);
        }
      }
      cJSON_Delete(root);
      if (res)
        return res;
    }
  }
  return NULL;
}


/* Turn fill_completion()'s "exit=N line1 | line2" back into readable body text:
 * drop the redundant exit= prefix and un-flatten the " | " separators into
 * real newlines. Leaves `body` (the original summary) untouched on the block
 * so /export and copy still see what the runtime recorded. */
void job_summary_clean(char *dst, size_t n, const char *summary) {
  if (!dst || n == 0)
    return;
  dst[0] = 0;
  if (!summary)
    return;
  const char *s = summary;
  while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t')
    s++;
  if (strncmp(s, "exit=", 5) == 0) {
    const char *p = s + 5;
    if (*p == '-')
      p++;
    if (isdigit((unsigned char)*p)) {
      while (isdigit((unsigned char)*p))
        p++;
      if (*p == ' ') {
        while (*p == ' ')
          p++;
        s = p;
      } else if (*p == 0) {
        return;
      }
    }
  }
  size_t o = 0;
  for (size_t i = 0; s[i] && o + 1 < n;) {
    if (s[i] == ' ' && s[i + 1] == '|' && s[i + 2] == ' ') {
      while (o > 0 && dst[o - 1] == ' ')
        o--;
      dst[o++] = '\n';
      i += 3;
    } else {
      dst[o++] = s[i++];
    }
  }
  while (o > 0 && (dst[o - 1] == '\n' || dst[o - 1] == ' '))
    o--;
  dst[o] = 0;
}

void attach_tool_output_from_session(tui_t *t, block_t *b) {
  if (!b || b->kind != BLK_TOOL || !b->tool_id[0])
    return;
  cst_session_t *s = cst_agent_session(t->agent);
  if (!s)
    return;
  cst_session_lock(s);
  int n = cst_session_count(s);
  for (int i = n - 1; i >= 0; i--) {
    const cst_message_t *m = cst_session_get(s, i);
    if (!msg_is_tool_result(m))
      continue;
    if (strcmp(m->tool_call_id, b->tool_id) != 0)
      continue;
    const char *body;
    size_t len;
    tool_result_view(m->content, &body, &len);
    block_set_body(b, body, len);
    break;
  }
  cst_session_unlock(s);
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
  case 31:
  case 91:
    st->pair = CP_ERROR;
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
  case 34:
  case 94:
    st->pair = CP_ACCENT;
    break;
  case 90:
    st->pair = CP_MUTED;
    break;
  case 97:
    st->pair = CP_BRIGHT;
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

static wchar_t ascii_glyph(wchar_t wc) {
  if (!g_ascii || wc < 128)
    return wc;
  switch (wc) {
  case 0x2503: /* ┃ */
  case 0x2502: /* │ */
    return L'|';
  case 0x2500: /* ─ */
  case 0x254c: /* ╌ */
  case 0x00b7: /* · */
    return L'-';
  case 0x2501: /* ━ */
    return L'=';
  case 0x256d: /* ╭ */
  case 0x256e: /* ╮ */
  case 0x2570: /* ╰ */
  case 0x256f: /* ╯ */
    return L'+';
  case 0x25bc: /* ▼ */
  case 0x2193: /* ↓ */
    return L'v';
  case 0x25b6: /* ▶ */
  case 0x25b8: /* ▸ */
  case 0x2192: /* → */
    return L'>';
  case 0x2190: /* ← */
    return L'<';
  case 0x2191: /* ↑ */
    return L'^';
  case 0x2026: /* … */
    return L'.';
  case 0x2713: /* ✓ */
    return L'x';
  case 0x25cb: /* ○ */
    return L'o';
  case 0x25cf: /* ● */
  case 0x2022: /* • */
    return L'*';
  case 0x25a3: /* ▣ */
    return L'#';
  default:
    return g_utf8 ? wc : L'?';
  }
}

int put_wc(WINDOW *win, int y, int col, wchar_t wc, int attrs) {
  /* Negative columns make ncurses store a bad lastchar; next wnoutrefresh
   * then indexes the cchar_t row with that value and SIGSEGVs. */
  if (!win || col < 0 || y < 0)
    return 0;
  wc = ascii_glyph(wc);
  cchar_t cc;
  wchar_t wstr[2] = {wc, 0};
  short pair = (short)PAIR_NUMBER(attrs);
  attr_t a = (attr_t)(attrs & ~(attr_t)A_COLOR);
  if (setcchar(&cc, wstr, a, pair, NULL) == ERR) {
    if (wc < 128) {
      mvwaddch(win, y, col, (chtype)wc | (chtype)attrs);
    } else {
      /* ncurses refuses wide characters outside a UTF-8 locale. The terminal
       * is usually UTF-8 anyway, so write the bytes instead of "?": the text
       * stays readable and the column math still matches the width table. */
      char mb[4];
      int k = os_utf8_encode((unsigned long)wc, mb);
      if (k > 0) {
        wattron(win, (attr_t)attrs);
        mvwaddnstr(win, y, col, mb, k);
        wattroff(win, (attr_t)attrs);
      } else {
        mvwaddstr(win, y, col, "?");
      }
    }
    return utf8_width(wc);
  }
  mvwadd_wch(win, y, col, &cc);
  return utf8_width(wc);
}

/* Flatten blocks into display lines (plain text with optional ANSI in body).
 * The dline_t/dlines_t types live up with block_t, which caches them. */

void dlines_free(dlines_t *dl) {
  if (!dl)
    return;
  if (!dl->borrowed)
    for (int i = 0; i < dl->n; i++)
      free(dl->lines[i].text);
  free(dl->lines);
  dl->lines = NULL;
  dl->n = dl->cap = 0;
  dl->borrowed = 0;
}

static int dlines_reserve(dlines_t *dl, int extra) {
  if (dl->n + extra <= dl->cap)
    return 0;
  int nc = dl->cap ? dl->cap : 256;
  while (nc < dl->n + extra)
    nc *= 2;
  dline_t *ni = realloc(dl->lines, (size_t)nc * sizeof(dline_t));
  if (!ni)
    return -1;
  dl->lines = ni;
  dl->cap = nc;
  return 0;
}

int dlines_push(dlines_t *dl, const char *text, int pair, int bold,
                       int dim) {
  if (dlines_reserve(dl, 1) != 0)
    return -1;
  dline_t *L = &dl->lines[dl->n++];
  L->text = xstrdup(text ? text : "");
  L->pair = pair;
  L->bold = bold;
  L->dim = dim;
  L->indent = 0;
  L->fill = 0;
  L->bar = 0;
  L->blk = g_dl_blk;
  L->cont = 0;
  L->cont_pad = 0;
  return 0;
}

/* Shares a line built elsewhere (a block cache); the caller keeps ownership. */
static void dlines_push_ref(dlines_t *dl, const dline_t *src) {
  if (dlines_reserve(dl, 1) != 0)
    return;
  dl->lines[dl->n++] = *src;
}

/* Raised row: bar in column 0, the rest painted with `fill`. */
static void dlines_push_box(dlines_t *dl, const char *text, int pair,
                            int fill, int bar) {
  if (dlines_push(dl, text, pair, 0, 0) == 0) {
    dl->lines[dl->n - 1].fill = fill;
    dl->lines[dl->n - 1].bar = bar;
  }
}

static int cjk_closing(wchar_t wc) {
  switch (wc) {
  case 0x3001: case 0x3002: case 0xFF0C: case 0xFF0E: case 0xFF1A:
  case 0xFF1B: case 0xFF01: case 0xFF1F: case 0xFF09: case 0xFF3D:
  case 0xFF5D: case 0x300D: case 0x300F: case 0x3011: case 0x3015:
  case 0x3009: case 0x300B: case 0x3017: case 0x2026: case 0x2014:
  case 0x2015: case 0xFF5E: case 0x201D: case 0x2019:
    return 1;
  default:
    return 0;
  }
}

static int cjk_opening(wchar_t wc) {
  switch (wc) {
  case 0xFF08: case 0xFF3B: case 0xFF5B: case 0x300C: case 0x300E:
  case 0x3010: case 0x3014: case 0x3008: case 0x300A: case 0x3016:
  case 0x3018: case 0x201C: case 0x2018:
    return 1;
  default:
    return 0;
  }
}

void push_wrapped(dlines_t *dl, const char *prefix, const char *body,
                         int width, int pair, int bold, int dim, int ansi) {
  (void)ansi;
  int pref_cols = prefix ? utf8_cols(prefix, strlen(prefix)) : 0;
  int body_w = width - pref_cols;
  if (body_w < 8)
    body_w = 8;

  if (!body || !body[0]) {
    dlines_push(dl, prefix ? prefix : "", pair, bold, dim);
    return;
  }

  /* Walk body; for ANSI text, wrap on visible columns skipping SGR. Break at
   * a space or between wide (CJK) characters when there is one, so words and
   * URLs are not split mid-token; CJK closing punctuation never starts a line
   * and opening brackets never end one. */
  size_t n = strlen(body);
  size_t i = 0;
  int first = 1, soft = 0;
  while (i < n && dl->n < MAX_RENDER_LINES) {
    size_t start = i;
    int col = 0;
    size_t brk_cut = (size_t)-1, brk_next = (size_t)-1;
    int saw_newline = 0;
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
        saw_newline = 1;
        break;
      }
      wchar_t wc;
      size_t eaten;
      utf8_decode(body + i, n - i, &wc, &eaten);
      int cw = utf8_width(wc);
      if (col + cw > body_w && col > 0)
        break;
      if (wc == L' ' && i > start) {
        brk_cut = i;
        brk_next = i + eaten;
      }
      col += cw;
      i += eaten;
      if (cw == 2) {
        brk_cut = i;
        brk_next = i;
      }
      if (col >= body_w)
        break;
    }
    size_t end = i;
    if (!saw_newline && i < n && brk_cut != (size_t)-1 && brk_cut > start) {
      end = brk_cut;
      i = brk_next;
    }
    if (end > start && body[end - 1] == '\n')
      end--;
    /* Kinsoku for wide punctuation: pull a closing mark onto the previous
     * line's tail (by moving the previous char down with it) and push an
     * opening bracket down instead of leaving it at the line end. */
    if (end > start && end < n) {
      size_t pl = utf8_prev_len(body + start, end - start);
      if (pl > 0 && end - pl > start) {
        wchar_t wc;
        size_t eat;
        utf8_decode(body + end - pl, pl, &wc, &eat);
        if (cjk_opening(wc)) {
          end -= pl;
          i = end;
        }
      }
    }
    if (i < n && i > start) {
      wchar_t wc;
      size_t eat;
      utf8_decode(body + i, n - i, &wc, &eat);
      if (cjk_closing(wc) && end > start) {
        size_t pl = utf8_prev_len(body + start, end - start);
        if (pl > 0 && end - pl > start) {
          end -= pl;
          i = end;
        }
      }
    }
    size_t chunk = end - start;
    size_t plen = 0, pad = 0;
    if (first) {
      plen = prefix ? strlen(prefix) : 0;
    } else {
      /* continuation indent matching prefix visual width */
      pad = pref_cols < 0 ? 0 : (size_t)pref_cols;
      if (pad > 40)
        pad = 40;
      plen = pad;
    }
    char *line = malloc(plen + chunk + 1);
    if (!line)
      break;
    if (first) {
      if (plen)
        memcpy(line, prefix, plen);
    } else if (pad) {
      memset(line, ' ', pad);
    }
    if (chunk)
      memcpy(line + plen, body + start, chunk);
    line[plen + chunk] = 0;
    if (dlines_push(dl, line, pair, bold, dim) == 0 && soft) {
      dl->lines[dl->n - 1].cont = 1;
      dl->lines[dl->n - 1].cont_pad = first ? 0 : (int)pad;
    }
    free(line);
    first = 0;
    soft = !saw_newline;
  }
  if (i < n) {
    char note[160];
    snprintf(note, sizeof(note),
             "%s… (truncated at %d display lines; %zu bytes omitted)",
             pref_cols > 0 ? "  " : "", MAX_RENDER_LINES, n - i);
    dlines_push(dl, note, pair, 0, 1);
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

void diff_extract_path(const char *body, const char *fallback,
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


void diff_count_stats(const char *body, diff_stats_t *st) {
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
    char more[160];
    snprintf(more, sizeof(more), "│ %s", "");
    char mf[128];
    cst_trf(CST_STR_MORE_LINES_FMT, mf, sizeof(mf), total_content - shown);
    snprintf(more, sizeof(more), "│ %s", mf);
    dlines_push(dl, more, CP_MUTED, 0, 1);
  }
}

void push_diff_or_body(dlines_t *dl, const char *body, int width,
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
  char head[1024];

  switch (b->kind) {
  case BLK_USER: {
    int n0 = dl->n;
    dlines_push_box(dl, "", CP_BOX, CP_BOX, CP_BOX_ACCENT);
    push_wrapped(dl, "  ", b->body ? b->body : "", width - 1, CP_BOX, 0, 0, 0);
    for (int i = n0 + 1; i < dl->n; i++) {
      dl->lines[i].fill = CP_BOX;
      dl->lines[i].bar = CP_BOX_ACCENT;
    }
    dlines_push_box(dl, "", CP_BOX, CP_BOX, CP_BOX_ACCENT);
    dlines_push(dl, "", 0, 0, 0);
    break;
  }

  case BLK_ASSISTANT: {
    const char *src = b->render ? b->render : (b->body ? b->body : "");
    push_wrapped(dl, "", src, width, CP_PANEL, 0, 0, 1);
    dlines_push(dl, "", 0, 0, 0);
    break;
  }

  case BLK_THINK:
    snprintf(head, sizeof(head), "%s %s", b->expanded ? "-" : "+",
             b->title ? b->title : cst_tr(CST_STR_THOUGHT));
    dlines_push(dl, head, CP_PRIMARY, 0, 0);
    if (b->expanded)
      push_wrapped(dl, "  ", b->body ? b->body : "", width, CP_MUTED, 0, 1, 0);
    dlines_push(dl, "", 0, 0, 0);
    break;

  case BLK_FOOTER:
    snprintf(head, sizeof(head), "\033[34m%s\033[0m %s",
             g_ascii ? "#" : "▣", b->body ? b->body : "");
    dlines_push(dl, head, CP_MUTED, 0, 0);
    dlines_push(dl, "", 0, 0, 0);
    break;

  case BLK_TOOL: {
    int exp = details_all || b->expanded;
    int denied = (strncmp(b->meta, "denied", 6) == 0);
    int is_write = (strcmp(b->tool_name, "write_file") == 0);
    int is_file_edit = cst_tool_is_write(b->tool_name);
    const char *verb_done =
        is_write ? cst_tr(CST_STR_V_WROTE) : cst_tr(CST_STR_V_EDIT_DONE);
    const char *verb_run =
        is_write ? cst_tr(CST_STR_V_WRITE) : cst_tr(CST_STR_V_EDIT);
    if (strcmp(b->tool_name, "delete_file") == 0)
      verb_done = cst_tr(CST_STR_V_DELETED), verb_run = cst_tr(CST_STR_V_DELETE);
    else if (strcmp(b->tool_name, "move_file") == 0)
      verb_done = cst_tr(CST_STR_V_MOVED), verb_run = cst_tr(CST_STR_V_MOVE);
    int done = (strncmp(b->meta, "exit=", 5) == 0) ||
               (strcmp(b->meta, "done") == 0) ||
               (b->body && body_looks_like_diff(b->body));

    if (is_file_edit && !denied) {
      char path[256];
      diff_extract_path(b->body, b->title, path, sizeof(path));
      if (!path[0] && b->title && b->title[0])
        snprintf(path, sizeof(path), "%s", b->title);
      if (!path[0])
        snprintf(path, sizeof(path), "%s", cst_tr(CST_STR_FILE));

      diff_stats_t st = {0};
      if (b->body)
        diff_count_stats(b->body, &st);

      char head[512];
      if (done) {
        /* OpenCode: ← Wrote path / ← Edit path  +N -M */
        snprintf(head, sizeof(head),
                 "│ ← %s %.200s   \033[32m+%d\033[0m  \033[31m-%d\033[0m",
                 verb_done, path, st.additions, st.deletions);
      } else {
        snprintf(head, sizeof(head), "│ ← %s %.200s  %.100s", verb_run, path,
                 b->meta[0] ? b->meta : "…");
      }
      dlines_push(dl, head, CP_MUTED, 0, 0);
      if (done || exp)
        push_diff_or_body(dl, b->body, width, CP_MUTED, b->expanded,
                          TOOL_PREVIEW_LINES, details_all);
      dlines_push(dl, "", 0, 0, 0);
    } else {
      /* Single-line summary by default; body is expanded only on demand
       * (Enter on the last tool, /details, or /thinking-style toggle). */
      int failed = !denied && strncmp(b->meta, "exit=", 5) == 0 &&
                   strncmp(b->meta, "exit=0", 6) != 0;
      int ok = !denied && !failed && (strncmp(b->meta, "exit=0", 6) == 0 ||
                                      strcmp(b->meta, "done") == 0);
      const char *dot = (denied || failed) ? (g_ascii ? "x" : "✗")
                           : ok ? (g_ascii ? "*" : "✓")
                                : (g_ascii ? "o" : "◌");
      char status_short[96];
      status_short[0] = 0;
      if (denied) {
        snprintf(status_short, sizeof(status_short), "denied");
      } else if (b->meta[0]) {
        snprintf(status_short, sizeof(status_short), "%.80s", b->meta);
      }
      /* utf8_fit_cols returns a byte offset; 64 display columns can be up to
       * 256 UTF-8 bytes, so keep room for the leading space and NUL. */
      char title[320];
      title[0] = 0;
      if (b->title && b->title[0]) {
        size_t tw = utf8_fit_cols(b->title, strlen(b->title), 64);
        snprintf(title, sizeof(title), " %.*s", (int)tw, b->title);
      }
      const char *hint = (!exp && !details_all && b->body && b->body[0])
                             ? (g_ascii ? "  \033[2m>\033[22m"
                                        : "  \033[2m▸\033[22m")
                             : "";
      {
        char sub[768];
        snprintf(sub, sizeof(sub), "%s\033[90m%s%s\033[39m%s", title,
                 status_short[0] ? "  " : "", status_short, hint);
        snprintf(head, sizeof(head),
                 "\033[%sm%s\033[39m \033[97m%s\033[39m%s",
                 denied || failed ? "31" : ok ? "32" : "33", dot,
                 b->tool_name[0] ? b->tool_name : cst_tr(CST_STR_TOOL), sub);
      }
      int h0 = dl->n;
      dlines_push(dl, head, CP_PANEL, 0, 0);
      /* Thin left rail ties the summary and its expanded output together.
       * Indent 2 leaves one column of air between the rail and the status dot. */
      dl->lines[h0].bar = CP_BOX_ACCENT;
      dl->lines[h0].indent = 2;
      if (exp) {
        int b0 = dl->n;
        char *clean = clean_tool_body(b->body);
        push_diff_or_body(dl, clean ? clean : b->body, width,
                          denied ? CP_ERROR : CP_MUTED, 1, TOOL_PREVIEW_LINES,
                          details_all);
        free(clean);
        for (int i = b0; i < dl->n; i++)
          dl->lines[i].bar = CP_BOX_MUTED;
      }
      dlines_push(dl, "", 0, 0, 0);
    }
    break;
  }

  case BLK_JOB: {
    int exp = details_all || b->expanded;
    char st[32] = "completed";
    int exit_code = 0;
    long ms = 0;
    if (b->meta[0])
      sscanf(b->meta, "%31[^|]|%d|%ld", st, &exit_code, &ms);
    int cancelled = strcmp(st, "cancelled") == 0;
    int ok = !cancelled && exit_code == 0 && strcmp(st, "completed") == 0;
    const char *dot = ok ? (g_ascii ? "*" : "✓")
                         : cancelled ? "-" : (g_ascii ? "x" : "✗");
    const char *dot_c = ok ? "32" : cancelled ? "90" : "31";
    const char *state_txt = cancelled ? cst_tr(CST_STR_JOB_CANCELLED)
                            : ok ? cst_tr(CST_STR_JOB_DONE)
                                 : cst_tr(CST_STR_JOB_FAILED);
    char time_part[24];
    if (ms >= 100)
      snprintf(time_part, sizeof(time_part), " · %.1fs", ms / 1000.0);
    else if (ms > 0)
      snprintf(time_part, sizeof(time_part), " · <0.1s");
    else
      time_part[0] = 0;
    char exit_part[24] = "";
    if (exit_code != 0 && !cancelled)
      snprintf(exit_part, sizeof(exit_part), " exit %d", exit_code);
    char state_part[256];
    snprintf(state_part, sizeof(state_part), "\033[%sm%s%s%s\033[39m",
             ok ? "90" : cancelled ? "90" : "31", state_txt, exit_part,
             time_part);
    const char *hint = (!exp && b->body && b->body[0])
                           ? (g_ascii ? "  \033[2m>\033[22m"
                                      : "  \033[2m▸\033[22m")
                           : "";
    snprintf(head, sizeof(head),
             "\033[%sm%s\033[39m \033[97m%s\033[39m \033[90m%s\033[39m  %s%s",
             dot_c, dot, cst_tr(CST_STR_JOB_LABEL),
             b->title ? b->title : "", state_part, hint);
    int h0 = dl->n;
    dlines_push(dl, head, CP_PANEL, 0, 0);
    dl->lines[h0].bar = ok ? CP_BOX_ACCENT : CP_ERROR;
    if (exp && b->body && b->body[0]) {
      int b0 = dl->n;
      push_diff_or_body(dl, b->body, width, cancelled ? CP_MUTED : CP_PANEL, 1,
                        TOOL_PREVIEW_LINES, details_all);
      for (int i = b0; i < dl->n; i++)
        dl->lines[i].bar = CP_BOX_MUTED;
    }
    dlines_push(dl, "", 0, 0, 0);
    break;
  }

  case BLK_STATUS:
  case BLK_SYSTEM:
    snprintf(head, sizeof(head), "%s%s%s", b->title ? b->title : "",
             (b->title && b->body && b->body[0]) ? " " : "",
             b->body ? b->body : "");
    push_wrapped(dl, "", head, width, CP_MUTED, 0, 1, 0);
    break;
  }
}

/* Non-box lines sit two columns right of the user-message bar. */
#define LOG_INDENT 2

static void block_to_lines_indented(const block_t *b, int width,
                                    int details_all, dlines_t *dl) {
  int n0 = dl->n;
  if (b->kind == BLK_USER) {
    block_to_lines(b, width, details_all, dl);
    return;
  }
  block_to_lines(b, width - LOG_INDENT, details_all, dl);
  for (int i = n0; i < dl->n; i++)
    if (!dl->lines[i].fill)
      dl->lines[i].indent = LOG_INDENT;
}

/* A block's cache is still good when nothing that feeds block_to_lines has
 * moved: same width and detail level, same fold state, same text. rev covers
 * the setters; the pointers catch a direct field write. */
static int block_cache_ok(const block_t *b, int width, int details_all) {
  return b->cache_w == width && b->cache_details == details_all &&
         b->cache_expanded == b->expanded && b->cache_rev == b->rev &&
         b->cache_body == b->body && b->cache_render == b->render &&
         b->cache_title == b->title && strcmp(b->cache_meta, b->meta) == 0;
}

static void block_cache_store(block_t *b, int width, int details_all) {
  b->cache_w = width;
  b->cache_details = details_all;
  b->cache_expanded = b->expanded;
  b->cache_rev = b->rev;
  b->cache_body = b->body;
  b->cache_render = b->render;
  b->cache_title = b->title;
  snprintf(b->cache_meta, sizeof(b->cache_meta), "%s", b->meta);
}

/* Flattens the transcript for the current width. Finished blocks keep their
 * wrapped lines between frames — a streaming tick only re-wraps the live
 * block — and `dl` borrows those lines instead of copying them.
 * When `dl` is already a borrowed buffer (resident disp_dl), keep its array
 * capacity and only reset the length so spinner ticks avoid realloc churn. */
void build_display(tui_t *t, dlines_t *dl, int width) {
  if (dl->borrowed && dl->lines) {
    dl->n = 0;
  } else {
    dlines_free(dl);
    dl->lines = NULL;
    dl->n = dl->cap = 0;
  }
  dl->borrowed = 1;
  for (int i = 0; i < t->hist.n; i++) {
    block_t *b = &t->hist.items[i];
    if (!block_cache_ok(b, width, t->details_all)) {
      dlines_free(&b->cache);
      g_dl_blk = i;
      block_to_lines_indented(b, width, t->details_all, &b->cache);
      g_dl_blk = -1;
      block_cache_store(b, width, t->details_all);
    }
    for (int k = 0; k < b->cache.n; k++)
      dlines_push_ref(dl, &b->cache.lines[k]);
  }
  dlines_free(&t->live_dl);
  if (t->as_live) {
    block_t live = t->live;
    char *glitch = NULL;
    if (t->motion_on && t->busy) {
      const char *src =
          t->live.render ? t->live.render : (t->live.body ? t->live.body : "");
      glitch = glitch_stream_frontier(src, t->spin);
      if (glitch)
        live.render = glitch;
    }
    g_dl_blk = -1; /* the live block has no history index */
    block_to_lines_indented(&live, width, t->details_all, &t->live_dl);
    for (int k = 0; k < t->live_dl.n; k++)
      dlines_push_ref(dl, &t->live_dl.lines[k]);
    free(glitch);
  }
}

/* Draws s at (y, x0) within maxw columns; returns the columns used. */
int draw_ansi_at(WINDOW *win, int y, int x0, int maxw, const char *s,
                        int base_pair, int base_bold, int base_dim) {
  sty_t sty = {0};
  sty.pair = base_pair;
  if (base_bold)
    sty.attrs |= A_BOLD;
  if (base_dim)
    sty.attrs |= A_DIM;
  if (maxw < 0)
    maxw = 0;
  if (x0 < 0) {
    /* Shift the clip window right so screen columns stay non-negative. */
    maxw += x0;
    if (maxw < 0)
      maxw = 0;
    x0 = 0;
  }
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
    wc = ascii_glyph(wc);
    /* A tab is one column to wcwidth() but advances to the next tab stop in
     * the terminal, so draw the spaces ourselves. */
    int cw = wc == L'\t' ? 8 - (col % 8) : utf8_width(wc);
    if (cw < 0)
      cw = 1;
    /* Zero-width (ZWJ / variation selectors): never put_wc at screen col 0 —
     * ncurses merges into the previous cell and can drive lastchar negative. */
    if (cw == 0) {
      i += eaten;
      continue;
    }
    if (col + cw > maxw)
      break;
    int attrs = sty.attrs;
    if (sty.pair && HAS_COLOR())
      attrs |= COLOR_PAIR(sty.pair);
    else if (base_pair && HAS_COLOR())
      attrs |= COLOR_PAIR(base_pair);
    if (wc == L'\t') {
      for (int k = 0; k < cw; k++)
        put_wc(win, y, x0 + col + k, L' ', attrs);
    } else {
      put_wc(win, y, x0 + col, wc, attrs);
    }
    col += cw;
    i += eaten;
  }
  return col;
}

void draw_ansi_line(WINDOW *win, int y, int maxw, const char *s,
                           int base_pair, int base_bold, int base_dim) {
  draw_ansi_at(win, y, 0, maxw, s, base_pair, base_bold, base_dim);
}

double since_ms(const struct timespec *t0) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (double)(now.tv_sec - t0->tv_sec) * 1000.0 +
         (double)(now.tv_nsec - t0->tv_nsec) / 1e6;
}

static const char *dot_sep(void) { return g_ascii ? " - " : " · "; }

/* Branch from the nearest .git/HEAD at or above dir (worktree files too). */
static void git_branch(const char *dir, char *out, size_t sz) {
  out[0] = 0;
  char d[OS_PATH_MAX], p[OS_PATH_MAX + 64], line[OS_PATH_MAX];
  snprintf(d, sizeof(d), "%s", dir);
  FILE *f = NULL;
  for (int depth = 0; depth < 64 && d[0]; depth++) {
    snprintf(p, sizeof(p), "%s/.git/HEAD", d);
    if ((f = fopen(p, "rb")) != NULL)
      break;
    snprintf(p, sizeof(p), "%s/.git", d);
    FILE *g = fopen(p, "rb");
    if (g) {
      int ok = fgets(line, sizeof(line), g) && strncmp(line, "gitdir: ", 8) == 0;
      fclose(g);
      if (ok) {
        line[strcspn(line, "\r\n")] = 0;
        int n = line[8] == '/'
                    ? snprintf(p, sizeof(p), "%s/HEAD", line + 8)
                    : snprintf(p, sizeof(p), "%s/%s/HEAD", d, line + 8);
        if (n > 0 && (size_t)n < sizeof(p))
          f = fopen(p, "rb");
        break;
      }
    }
    char *slash = strrchr(d, '/');
    if (!slash || slash == d)
      break;
    *slash = 0;
  }
  if (!f)
    return;
  if (fgets(line, sizeof(line), f)) {
    line[strcspn(line, "\r\n")] = 0;
    const char *ref = strncmp(line, "ref: refs/heads/", 16) == 0 ? line + 16
                                                                : line;
    size_t n = ref == line ? 7 : strlen(ref);
    if (n >= sz)
      n = sz - 1;
    memcpy(out, ref, n);
    out[n] = 0;
  }
  fclose(f);
}

void where_label(const char *ws, char *out, size_t sz) {
  const char *home = getenv("HOME");
  size_t hl = home ? strlen(home) : 0;
  char br[128];
  git_branch(ws, br, sizeof(br));
  int tilde = hl > 1 && strncmp(ws, home, hl) == 0 && (ws[hl] == '/' || !ws[hl]);
  int n = snprintf(out, sz, "%s%s%s%s", tilde ? "~" : "", tilde ? ws + hl : ws,
                   br[0] ? ":" : "", br);
  if (n < 0)
    out[0] = 0;
}

/* Display columns of s, ignoring escape sequences. */
int vis_cols(const char *s) {
  int cols = 0;
  size_t n = strlen(s), i = 0;
  while (i < n) {
    size_t sk = ansi_skip(s + i, n - i);
    if (sk) {
      i += sk;
      continue;
    }
    wchar_t wc;
    size_t eaten;
    utf8_decode(s + i, n - i, &wc, &eaten);
    cols += utf8_width(wc);
    i += eaten;
  }
  return cols;
}

static const char *spinner_frame(const tui_t *t) {
  static const char *const uni[] = {"⠋", "⠙", "⠹", "⠸", "⠼",
                                    "⠴", "⠦", "⠧", "⠇", "⠏"};
  static const char *const asc[] = {"|", "/", "-", "\\"};
  return g_ascii ? asc[t->spin % 4] : uni[t->spin % 10];
}

/* Seat Deck motion: short glyph sequences driven by t->spin (80ms ticks). */
const char *motion_fleet_frame(const tui_t *t) {
  static const char *const uni[] = {"✦ · ·", "· ✦ ·", "· · ✦", "· ✦ ·"};
  static const char *const asc[] = {"* . .", ". * .", ". . *", ". * ."};
  int i = (t->spin / 2) % 4;
  return g_ascii ? asc[i] : uni[i];
}

const char *seat_pulse_dot(const tui_t *t) {
  int on = 1;
  if (t->motion_on) {
    if (t->busy)
      on = (t->spin % 2) == 0;
    else
      on = ((t->spin / 6) % 2) == 0;
  }
  if (g_ascii)
    return on ? "*" : ".";
  return on ? "●" : "○";
}

int realm_fp_short(char out[9]) {
  out[0] = 0;
  cst_peer_info_t peers[1];
  if (cst_discover_local_list(NULL, peers, 1) > 0 && peers[0].realm_fp[0]) {
    snprintf(out, 9, "%.8s", peers[0].realm_fp);
    return 0;
  }
  char dir[OS_PATH_MAX];
  cst_realm_keys_t k;
  char fp[33];
  if (cst_realm_dir(dir, sizeof(dir)) == 0 && cst_realm_load(dir, &k) == 0 &&
      cst_realm_fingerprint(k.pk, fp) == 0) {
    snprintf(out, 9, "%.8s", fp);
    return 0;
  }
  return -1;
}

void draw_ctx_bar(char *out, size_t sz, int pct, int pulse_on) {
  int bar_w = 12;
  int fill = pct <= 0 ? 0 : pct >= 100 ? bar_w : (pct * bar_w) / 100;
  size_t o = 0;
  out[0] = 0;
  for (int i = 0; i < bar_w && o + 4 < sz; i++) {
    const char *cell;
    if (i < fill) {
      if (pulse_on && pct >= 80 && i == fill - 1)
        cell = g_ascii ? "*" : "▓";
      else
        cell = g_ascii ? "=" : "█";
    } else {
      cell = g_ascii ? "." : "░";
    }
    size_t n = strlen(cell);
    memcpy(out + o, cell, n);
    o += n;
    out[o] = 0;
  }
}

void fmt_tokens(long n, char *out, size_t sz) {
  if (n >= 1000000)
    snprintf(out, sz, "%.1fM", (double)n / 1e6);
  else if (n >= 1000)
    snprintf(out, sz, "%.1fK", (double)n / 1e3);
  else
    snprintf(out, sz, "%ld", n);
}

int ctx_percent(const tui_t *t, long *used) {
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  long win = cfg ? cst_model_context_tokens(cfg->model) : 0;
  *used = cst_agent_last_prompt_tokens(t->agent);
  return win > 0 ? (int)(*used * 100 / win) : 0;
}

const char *money_sym(const char *cur) {
  if (g_ascii && strcmp(cur, "¥") == 0)
    return "CNY ";
  return cur;
}

int approval_mode(const tui_t *t) {
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  if (!cfg)
    return CST_APPROVAL_ASK;
  return cfg->auto_approve ? CST_APPROVAL_YOLO : cfg->approval;
}

void approval_label(const tui_t *t, char *out, size_t sz) {
  int a = approval_mode(t);
  if (a == CST_APPROVAL_YOLO)
    snprintf(out, sz, "YOLO");
  else if (a == CST_APPROVAL_AUTO)
    snprintf(out, sz, "auto%s%s", dot_sep(), t->sandbox_name ? t->sandbox_name : "rules");
  else
    snprintf(out, sz, "ask");
}

/* Bottom row: contextual status or key hints left; palette hint right. */
void draw_status(tui_t *t) {
  if (!t->status)
    return;
  werase(t->status);
  if (HAS_COLOR())
    wbkgd(t->status, COLOR_PAIR(CP_PANEL));
  int w = getmaxx(t->status);
  char right[160];
  int rw;
  t->cmd_x0 = t->cmd_x1 = -1;
  if (t->home) {
    snprintf(right, sizeof(right), "%s", CST_VERSION);
    rw = utf8_cols(right, strlen(right));
    draw_ansi_at(t->status, 0, w - rw - 1, rw, right, CP_MUTED, 0, 0);
  } else {
    snprintf(right, sizeof(right), "%s", cst_tr(CST_STR_PALETTE_HINT));
    rw = utf8_cols(right, strlen(right));
    if (rw > w - 2)
      rw = w - 2 > 0 ? w - 2 : 0;
    if (rw > 0)
      draw_ansi_at(t->status, 0, w - rw - 1, rw, right, CP_MUTED, 0, 0);
    t->cmd_x1 = w - rw - 1;
    t->cmd_x0 = t->cmd_x1 - rw + 1;
  }
  int lw = w - rw - 4;
  if (lw < 1) {
    wnoutrefresh(t->status);
    return;
  }
  if (t->busy) {
    char line[600];
    if (t->attach_prog_active) {
      if (t->attach_cancelling) {
        snprintf(line, sizeof(line), "%s %s", spinner_frame(t),
                 cst_tr(CST_STR_CANCELLING));
      } else {
        long long total = t->attach_prog_total;
        int pct = 0;
        if (total > 0)
          pct = (int)((double)t->attach_prog_done * 100.0 / (double)total +
                      0.5);
        if (pct < 0)
          pct = 0;
        if (pct > 100)
          pct = 100;
        int barw = lw >= 72 ? 24 : lw >= 52 ? 16 : lw >= 36 ? 10 : 4;
        char bar[80];
        int fill = pct * barw / 100;
        int o = 0;
        for (int i = 0; i < barw && o + 4 < (int)sizeof(bar); i++) {
          const char *g = i < fill ? (g_ascii ? "#" : "━") : (g_ascii ? "-" : "─");
          size_t gl = strlen(g);
          memcpy(bar + o, g, gl);
          o += (int)gl;
        }
        bar[o] = 0;
        char nm[96];
        size_t fit = utf8_fit_cols(t->attach_prog_name,
                                   strlen(t->attach_prog_name),
                                   lw >= 72 ? 24 : 14);
        snprintf(nm, sizeof(nm), "%.*s", (int)fit, t->attach_prog_name);
        snprintf(line, sizeof(line), "%s %s %s [%s] %d%%",
                 cst_tr(CST_STR_ATTACHING), spinner_frame(t), nm, bar, pct);
      }
      draw_ansi_at(t->status, 0, 1, lw - 1, line, CP_MUTED, 0, 0);
    } else {
      snprintf(line, sizeof(line), "%s %s", spinner_frame(t),
               t->status_msg[0] ? t->status_msg : cst_tr(CST_STR_WORKING));
      draw_ansi_at(t->status, 0, 1, lw - 1, line, CP_MUTED, 0, 0);
    }
  } else if (t->status_msg[0]) {
    draw_ansi_at(t->status, 0, 1, lw - 1, t->status_msg, CP_MUTED, 0, 0);
  } else {
    draw_ansi_at(t->status, 0, 1, lw - 1, cst_tr(CST_STR_HINT_ROW),
                 CP_MUTED, 0, 1);
  }
  wnoutrefresh(t->status);
}

/* Mode row inside the composer: Build/Plan · mode · effort left; approval /
 * sandbox (or live progress) right — all on one baseline, nothing floating. */
static void draw_mode_line(tui_t *t, WINDOW *w, int y, int maxw) {
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  if (!cfg)
    return;
  const char *eff = cst_effort_wire(cfg->provider, cfg->model, cfg->effort)
                        ? cfg->effort
                        : NULL;
  const char *sb = t->sandbox_name ? t->sandbox_name : "rules";
  int mode_id = approval_mode(t);

  char right[160];
  int rpair = CP_BOX_MUTED;
  if (t->busy) {
    snprintf(right, sizeof(right), "%s %.0fs · %s", spinner_frame(t),
             since_ms(&t->turn_t0) / 1000.0, cst_tr(CST_STR_ESC_CANCEL_SHORT));
    rpair = CP_BOX_PRIMARY;
  } else if (mode_id == CST_APPROVAL_YOLO) {
    snprintf(right, sizeof(right), "YOLO · %s", sb);
    rpair = CP_BOX_PRIMARY;
  } else if (mode_id == CST_APPROVAL_AUTO) {
    snprintf(right, sizeof(right), "auto · %s", sb);
  } else {
    snprintf(right, sizeof(right), "ask · %s", sb);
  }
  int rw = utf8_cols(right, strlen(right));
  int right_room = rw > 0 ? rw + 2 : 0;

  int x = 2, room = maxw - x - right_room - 2;
  if (room < 8) {
    right_room = 0;
    room = maxw - x - 1;
  }
  x += draw_ansi_at(w, y, x, room, cfg->plan_mode ? cst_tr(CST_STR_PLAN)
                                                  : cst_tr(CST_STR_BUILD),
                    CP_BOX_PRIMARY, 1, 0);
  x += draw_ansi_at(w, y, x, maxw - x - right_room - 1, dot_sep(), CP_BOX_MUTED, 0, 0);
  x += draw_ansi_at(w, y, x, maxw - x - right_room - 1,
                    cst_mode_name(cfg->mode), CP_BOX_MUTED, 0, 0);
  if (eff && x + 4 < maxw - right_room) {
    x += draw_ansi_at(w, y, x, maxw - x - right_room - 1, dot_sep(), CP_BOX_MUTED, 0, 0);
    x += draw_ansi_at(w, y, x, maxw - x - right_room - 1, eff, CP_BOX_MUTED, 0, 0);
  }
  int npick = cst_agent_pending_count(t->agent);
  if (npick > 0 && x + 6 < maxw - right_room) {
    char mark[32];
    cst_trf(CST_STR_IMG_COUNT_FMT, mark, sizeof(mark), npick);
    x += draw_ansi_at(w, y, x, maxw - x - right_room - 1, dot_sep(), CP_BOX_MUTED, 0, 0);
    draw_ansi_at(w, y, x, maxw - x - right_room - 1, mark, CP_BOX_PRIMARY, 0, 0);
  }
  if (right_room && rw > 0)
    draw_ansi_at(w, y, maxw - rw - 2, rw, right, rpair,
                 !t->busy && mode_id == CST_APPROVAL_YOLO, 0);
}

/* Visual position of every byte offset: soft wrap at the window edge plus
 * hard newlines. Calls fn(ud, offset, row, col, wc, width) per character and
 * returns the row count; cursor row/col are reported for t->cur. */

int input_layout(const tui_t *t, input_cell_fn fn, void *ud,
                        int *cur_row, int *cur_col) {
  int row = 0, col = IN_COL;
  int right = (t->in_w > 0 ? t->in_w : t->cols) - 2;
  *cur_row = 0;
  *cur_col = IN_COL;
  size_t i = 0;
  while (i < t->in_len) {
    if (i == t->cur) {
      *cur_row = row;
      *cur_col = col;
    }
    if (t->inbuf[i] == '\n') {
      row++;
      col = IN_COL;
      i++;
      continue;
    }
    wchar_t wc;
    size_t eaten;
    utf8_decode(t->inbuf + i, t->in_len - i, &wc, &eaten);
    if (wc == L'\t')
      wc = L' ';
    int cw = utf8_width(wc);
    if (col + cw > right && col > IN_COL) {
      row++;
      col = IN_COL;
    }
    if (fn)
      fn(ud, row, col, wc, cw);
    col += cw;
    i += eaten;
  }
  if (t->cur >= t->in_len) {
    if (col >= right) {
      row++;
      col = IN_COL;
    }
    *cur_row = row;
    *cur_col = col;
  }
  return row + 1;
}

typedef struct {
  WINDOW *win;
  int top, h, attrs;
  int row0; /* window row of the first visible input line */
} input_draw_t;

static void input_draw_cell(void *ud, int row, int col, wchar_t wc, int cw) {
  (void)cw;
  input_draw_t *d = ud;
  if (row < d->top || row >= d->top + d->h)
    return;
  put_wc(d->win, d->row0 + row - d->top, col, wc, d->attrs);
}

void draw_input(tui_t *t) {
  if (!t->input)
    return;
  WINDOW *w = t->input;
  if (HAS_COLOR())
    wbkgd(w, COLOR_PAIR(CP_BOX));
  werase(w);
  int bh, bw;
  getmaxyx(w, bh, bw);
  int h = t->input_rows > 0 ? t->input_rows : 1;
  int pad = (bh - h - 1) / 2; /* rows above the text */
  if (pad < 0)
    pad = 0;
  int bar = HAS_COLOR() ? (int)COLOR_PAIR(CP_BOX_ACCENT) : 0;
  int edge = HAS_COLOR() ? (int)COLOR_PAIR(CP_BOX_MUTED) : 0;
  /* Rounded composer card: left rail in accent, rest quiet, corners kept
   * intact (never overwrite top-left/bottom-left with a side bar). */
  if (bh >= 2 && bw >= 4) {
    put_wc(w, 0, 0, g_ascii ? L'+' : L'╭', bar);
    for (int x = 1; x < bw - 1; x++)
      put_wc(w, 0, x, g_ascii ? L'-' : L'─', edge);
    put_wc(w, 0, bw - 1, g_ascii ? L'+' : L'╮', bar);
    put_wc(w, bh - 1, 0, g_ascii ? L'+' : L'╰', bar);
    for (int x = 1; x < bw - 1; x++)
      put_wc(w, bh - 1, x, g_ascii ? L'-' : L'─', edge);
    put_wc(w, bh - 1, bw - 1, g_ascii ? L'+' : L'╯', bar);
  }
  for (int r = 1; r < bh - 1; r++) {
    put_wc(w, r, 0, g_ascii ? L'|' : L'│', bar);
    put_wc(w, r, bw - 1, g_ascii ? L'|' : L'│', edge);
  }
  draw_mode_line(t, w, pad + h, bw);
  int cr, cc;
  input_layout(t, NULL, NULL, &cr, &cc);
  int top = cr >= h ? cr - h + 1 : 0;
  if (top > 0)
    put_wc(w, pad, 1, g_ascii ? L'^' : L'↑',
           HAS_COLOR() ? (int)COLOR_PAIR(CP_BOX_MUTED) : 0);
  if (t->in_len == 0) {
    const char *hint = t->busy ? cst_tr(CST_STR_INPUT_BUSY_HINT)
                               : cst_tr(CST_STR_INPUT_PLACEHOLDER);
    draw_ansi_at(w, pad, IN_COL, bw - IN_COL - 2, hint, CP_BOX_MUTED, 0, 0);
    wmove(w, pad, IN_COL);
    wnoutrefresh(w);
    return;
  }
  input_draw_t d = {w, top, h, HAS_COLOR() ? (int)COLOR_PAIR(CP_BOX) : 0, pad};
  input_layout(t, input_draw_cell, &d, &cr, &cc);
  if (cc >= bw)
    cc = bw - 1;
  wmove(w, pad + cr - top, cc);
  wnoutrefresh(w);
}

/* Popup of up to `room` rows at logw (y, x): growing upward from y when
 * up, else downward. Rows are recorded for mouse picks. */
void draw_completion(tui_t *t, int y, int x, int bw, int room, int up) {
  t->comp_drawn = t->comp_n;
  g_comp_y0 = -1;
  if (t->comp_n <= 0 || room < 1 || bw < 4)
    return;
  int n = t->comp_n < room ? t->comp_n : room;
  int y0 = up ? y - n + 1 : y;
  g_comp_y0 = t->log_y + y0;
  g_comp_x0 = t->log_x + x;
  g_comp_w = bw;
  for (int i = 0; i < n; i++) {
    const comp_item_t *c = &t->comp[i];
    int sel = i == t->comp_sel;
    int attrs = HAS_COLOR() ? (int)COLOR_PAIR(sel ? CP_SEL : CP_BOX)
                            : (sel ? A_REVERSE : 0);
    for (int k = 0; k < bw; k++)
      put_wc(t->logw, y0 + i, x + k, L' ', attrs);
    char line[420];
    snprintf(line, sizeof(line), "%-22s ", c->text);
    int used = draw_ansi_at(t->logw, y0 + i, x + 1, bw - 2, line,
                            sel ? CP_SEL : CP_BOX_BRIGHT, sel, 0);
    if (bw - 2 - used > 0)
      draw_ansi_at(t->logw, y0 + i, x + 1 + used, bw - 2 - used, c->desc,
                   sel ? CP_SEL : CP_BOX_MUTED, 0, 0);
  }
}

/* Task list panel above the status bar while todo_write has open items. */
int todo_open_items(const char *todo, int *total) {
  int open = 0, n = 0;
  for (const char *p = todo; p && *p;) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    if (len > 0) {
      n++;
      if (!(len >= 3 && strncmp(p, "[x]", 3) == 0))
        open++;
    }
    p = nl ? nl + 1 : p + len;
  }
  if (total)
    *total = n;
  return open;
}

void draw_todo(tui_t *t) {
  if (!t->todow)
    return;
  werase(t->todow);
  if (HAS_COLOR())
    wbkgd(t->todow, COLOR_PAIR(CP_PANEL));
  int total = 0, open = todo_open_items(t->todo, &total);
  char head[96];
  snprintf(head, sizeof(head), g_ascii ? " Tasks %d/%d done  (Ctrl+T hides)"
                                       : " Tasks %d/%d done  · Ctrl+T hides",
           total - open, total);
  draw_ansi_line(t->todow, 0, getmaxx(t->todow) - 1, head, CP_PRIMARY, 1, 0);
  int row = 1, skipped = 0;
  int room = t->todo_rows - 1;
  /* keep the first unfinished item visible */
  int first_open = 0, idx = 0;
  for (const char *p = t->todo; p && *p; idx++) {
    const char *nl = strchr(p, '\n');
    if (strncmp(p, "[x]", 3) != 0) {
      first_open = idx;
      break;
    }
    p = nl ? nl + 1 : p + strlen(p);
  }
  int skip = first_open > 1 ? first_open - 1 : 0;
  if (total - skip < room)
    skip = total > room ? total - room : 0;
  idx = 0;
  for (const char *p = t->todo; p && *p && row <= room;) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    if (len >= 3 && idx++ >= skip) {
      const char *mark = "○";
      int pair = CP_PANEL, dim = 0;
      if (strncmp(p, "[x]", 3) == 0) {
        mark = "✓";
        pair = CP_SUCCESS;
        dim = 1;
      } else if (strncmp(p, "[~]", 3) == 0) {
        mark = "▸";
        pair = CP_PRIMARY;
      }
      char line[400];
      if (row == room && total - idx > 0) {
        snprintf(line, sizeof(line), "   … %d more", total - idx + 1);
        draw_ansi_line(t->todow, row, getmaxx(t->todow) - 1, line, CP_MUTED, 0, 1);
        break;
      }
      const char *txt = p + 3;
      while (txt < p + len && *txt == ' ')
        txt++;
      snprintf(line, sizeof(line), "  %s %.*s", mark, (int)(p + len - txt),
               txt);
      draw_ansi_line(t->todow, row++, getmaxx(t->todow) - 1, line, pair, 0, dim);
    } else if (len >= 3) {
      skipped++;
    }
    p = nl ? nl + 1 : p + len;
  }
  (void)skipped;
  wnoutrefresh(t->todow);
}
