#ifndef CST_TUI_INTERNAL_H
#define CST_TUI_INTERNAL_H

/* Shared between the translation units the TUI was split into (tui.c keeps
 * the driver: turn worker, key bindings, modal loops, main loop). Private to
 * the client; nothing here is installed or part of a public contract. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_keymap.h"
#include "cst_side_ask.h"
#include "cst_util.h"
#include "os_compat.h"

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
#include <windows.h>
#else
#include <langinfo.h>
#include <strings.h>
#include <unistd.h>
#endif

/* Curses: ncursesw (Unix and Windows), or PDCurses (wide) on Windows. */
#if defined(CST_USE_PDCURSES)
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
#else
#include <ncurses.h>
#endif
#ifdef _WIN32
#define wcwidth cst_wcwidth /* MinGW often lacks wcwidth */
#endif

/* Stage a subwindow into newscr only when its origin lies inside the current
 * virtual screen. After SIGWINCH ncurses shrinks stdscr/newscr before our loop
 * handles KEY_RESIZE and rebuilds child windows; refreshing a stale window
 * whose begx/begy is past newscr's edge makes ncurses compute a negative
 * available width and write past newscr's row buffers (SIGSEGV). */
void tui_stage_win(WINDOW *w);
#define wnoutrefresh(w) tui_stage_win(w)

/* Set once at startup (theme_init): NO_COLOR, an ASCII fallback, a console
 * font without the logo glyphs, and UTF-8 locales. */
extern int g_nocolor;
extern int g_ascii;
extern int g_logo_text;
extern int g_utf8;
#ifdef NCURSES_VERSION
#ifndef _WIN32
extern int g_kitty_on;
#endif
#endif
#define HAS_COLOR() (!g_nocolor && has_colors())

#define INPUT_CAP 32768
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
#define INPUT_MAX_ROWS 8
#define COMP_MAX 8
#define TODO_PANEL_MAX 6
#define ASK_OPTS_MAX 9
/* Our define_key() codes. ncurses numbers the terminfo extended keys (kLFT5,
 * kDC3, ...) from KEY_MAX up, and key codes must fit in 16 bits, so stay well
 * clear of the first and below the second. */
#define KEY_OWN_BASE (KEY_MAX + 0x1000)
/* Bracketed paste markers. */
#define KEY_PASTE_BEGIN (KEY_OWN_BASE + 1)
#define KEY_PASTE_END (KEY_OWN_BASE + 2)
/* Kitty keyboard protocol: the reply to CSI ? u, and CSI cp;1+mods u reports
 * bound as KEY_KITTY_BASE + cp * 8 + mods for ASCII code points. */
#define KEY_KITTY_REPLY (KEY_OWN_BASE + 3)
#define KEY_KITTY_BASE (KEY_OWN_BASE + 16)
#define KITTY_CP_END 128
/* Transcript selection states. */
#define SEL_NONE 0
#define SEL_PRESS 1 /* button down, not moved off the pressed cell yet */
#define SEL_DRAG 2
#define SEL_SHOWN 3 /* released; highlighted until the next input */
#define MULTI_CLICK_MS 400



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
  CP_DIFF_CTX,
  /* raised surfaces: input box / user message, sidebar */
  CP_BOX,
  CP_BOX_MUTED,
  CP_BOX_ACCENT,
  CP_BOX_PRIMARY,
  CP_BOX_BRIGHT,
  CP_SIDE,
  CP_SIDE_MUTED,
  CP_SIDE_BRIGHT,
  CP_SIDE_SUCCESS,
  CP_SIDE_PRIMARY,
  CP_ACCENT,  /* blue on panel */
  CP_BRIGHT,  /* near-white on panel */
  CP_LOGO_DIM,
  CP_SEL,     /* selected list row */
  CP_TOPBAR,  /* session chrome strip */
  CP_TOPBAR_MUTED,
  CP_TOPBAR_ACCENT
};

typedef enum {
  BLK_USER = 0,
  BLK_ASSISTANT,
  BLK_THINK,
  BLK_TOOL,
  BLK_STATUS,
  BLK_SYSTEM,
  BLK_FOOTER, /* "▣ Build · model · 4.7s" after a turn */
  BLK_JOB     /* collapsed background job completion card */
} block_kind_t;

/* One wrapped display line: the text plus how the renderer draws it. */
typedef struct {
  char *text; /* owned line content (may include ANSI) */
  int pair;   /* base color pair for whole line (0 = default) */
  int bold;
  int dim;
  int indent; /* columns left blank before text */
  int fill;   /* pair painted across the whole row (0 = none) */
  int bar;    /* pair for a "┃" in column 0 (0 = none) */
  int blk;    /* hist block index, -1 for live / none */
  int cont;     /* soft-wrapped continuation of the previous row */
  int cont_pad; /* leading columns of a continuation that only indent */
} dline_t;

typedef struct {
  dline_t *lines;
  int n;
  int cap;
  int borrowed; /* lines are owned by a block cache: free the array only */
} dlines_t;

typedef struct {
  block_kind_t kind;
  char *title;
  char *body;      /* raw text / markdown / tool output */
  char *render;    /* ANSI for assistant; NULL → draw body */
  int expanded;
  char meta[256];  /* phase / timing / detail */
  char tool_name[CTL_MAX_NAME];
  char tool_id[CTL_MAX_ID];
  /* Tool cards: no event can reach this card any more (done, denied, or the
   * turn that owned it ended). Call ids are only unique within a step, so a
   * later call reusing one must get its own card instead of this one. */
  int finished;
  unsigned long rev; /* bumped whenever title/body/render change */
  /* Wrapped lines for the width and detail level they were last laid out at,
   * so a streaming frame only re-wraps the blocks that changed. */
  int cache_w, cache_details, cache_expanded;
  unsigned long cache_rev;
  const char *cache_body, *cache_render, *cache_title;
  char cache_meta[256];
  dlines_t cache;
} block_t;

typedef struct {
  block_t *items;
  int n;
  int cap;
} blocks_t;

typedef struct {
  char text[256];
  char desc[112];
} comp_item_t;

typedef struct {
  cst_agent_t *agent;
  WINDOW *header;
  WINDOW *logw;
  WINDOW *todow;
  WINDOW *status;
  WINDOW *input;
  WINDOW *side;
  WINDOW *ask_log;   /* 旁问 transcript (right half when show_side_ask) */
  WINDOW *ask_input; /* 旁问 composer */
  int rows, cols;
  int input_rows; /* 1..INPUT_MAX_ROWS */
  int todo_rows;
  int home;       /* empty transcript: centered start screen */
  int show_side;  /* /sidebar */
  int show_side_ask; /* /side-ask — mid-screen split */
  int side_focus;    /* 0 = main composer, 1 = 旁问 composer */
  int motion_on;  /* /motion — Seat Deck ASCII micro-motion */
  int side_w;
  int ask_w; /* right pane width when show_side_ask */
  int in_x, in_y, in_w, in_h; /* input box, screen coords */
  int ask_in_x, ask_in_y, ask_in_w, ask_in_h;
  int ask_log_x, ask_log_y, ask_log_h;
  int log_x, log_y;           /* logw origin, screen coords */
  cst_side_ask_t *side_ask;
  char ask_inbuf[INPUT_CAP];
  size_t ask_in_len;
  size_t ask_cur;
  cst_buf_t ask_hist; /* sealed 旁问 transcript (plain text) */
  cst_buf_t ask_live; /* streaming assistant text */
  volatile int ask_dirty;
  int *row_blk;               /* logw row → hist block (-1 none) */
  int row_blk_cap;
  /* D5: skip full-window werase when only a few transcript rows changed. */
  unsigned long *paint_fp;    /* fingerprint of last painted logw row */
  int paint_fp_cap;
  int paint_h, paint_w;       /* logw size when paint_fp was last valid */
  int paint_force;            /* next draw_log must werase + repaint all */
  dlines_t disp_dl;           /* resident flatten; capacity reused across frames */
  int cmd_x0, cmd_x1;         /* "ctrl+p commands" in the status row */
  int mouse_on;
  int log_start;              /* display line shown in logw row 0 */
  /* Mouse selection in the transcript: display line + logw column. */
  int sel_state;              /* SEL_* */
  int sel_mode;               /* 1 characters, 2 words, 3 lines */
  int sel_ay, sel_ax;         /* anchor */
  int sel_y, sel_x;           /* current end */
  int sel_press_y, sel_press_x; /* screen cell of the press */
  int sel_clicks, sel_click_y, sel_click_x;
  struct timespec sel_click_at;
  const char *tip;
  const char *sandbox_name;   /* "landlock" / "seatbelt" / "rules" */
  char where[300];            /* ~/path:branch */

  blocks_t hist; /* sealed blocks */
  block_t live;  /* streaming assistant (kind set when as_live) */
  int as_live;
  char *md_live;
  size_t md_len;
  size_t md_cap;
  size_t md_shown;      /* bytes of md_live revealed on screen (drip buffer) */
  size_t md_rendered;   /* md_shown at the last live_render */
  double drip_carry;    /* fractional codepoints awaiting reveal */
  struct timespec drip_at;
  char *md_prefix_ansi; /* rendered md_live[0, md_prefix) for long replies */
  size_t md_prefix;
  struct timespec md_render_at;
  int show_thinking; /* /thinking: Thought blocks start expanded */
  cst_keymap_t km;
  int leader_pending;
  struct timespec leader_at;

  int log_scroll;
  dlines_t live_dl; /* wrapped lines of the streaming reply (see build_display) */
  char inbuf[INPUT_CAP];
  size_t in_len;
  size_t cur; /* cursor byte offset into inbuf */
  int in_paste;
  int paste_cr; /* last pasted byte was CR (fold CRLF) */
  int paste_side;      /* bracketed paste targets the 旁问 composer */
  int paste_truncated; /* paste hit INPUT_CAP and was cut short */
  size_t paste_at, paste_len0; /* cursor and length when the paste began */
  char status_msg[512];
  /* Deferred attachment preparation progress (worker → main, under t->mu). */
  volatile int attach_prog_active;
  volatile int attach_cancelling;
  int attach_prog_index, attach_prog_count;
  long long attach_prog_done, attach_prog_total;
  char attach_prog_name[160];
  char title[128]; /* session title or first prompt, for the header */
  struct timespec ctrlc_at;
  struct timespec turn_t0;
  int spin;

  /* "/" and "@" completion popup */
  comp_item_t comp[COMP_MAX];
  int comp_n, comp_sel, comp_kind; /* kind 1 = slash, 2 = file */
  size_t comp_start;
  int comp_off; /* dismissed with Esc until the input changes */
  int comp_drawn; /* popup rows currently on screen */
  char **files;
  int nfiles;
  struct timespec files_at;

  char *todo;
  int show_todo;
  volatile int need_layout;
  char *pending_prompt; /* set by /retry and /init */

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
  char *hist_draft; /* the live input while browsing */

  /* Busy-turn FIFO */
  char *queue[QUEUE_CAP];
  int queue_n;

  /* Permission handshake (worker → main). */
  volatile int perm_ask;
  volatile int perm_ans; /* -1 waiting, else CST_PERM_* */
  char perm_tool[CTL_MAX_NAME];
  char perm_detail[512];
  char *perm_preview;
  char perm_prefix[128];
  int perm_sandbox; /* asking to rerun a blocked command outside the sandbox */
  int perm_scroll;

  /* ask_user handshake (worker → main). */
  volatile int ask_pending;
  volatile int ask_done;
  int ask_rc;
  int ask_sel;
  int ask_nopts;
  char ask_q[1024];
  char ask_opts[ASK_OPTS_MAX][256];
  char ask_buf[1024];

  pthread_mutex_t mu;
  volatile int dirty;
  volatile int turn_done;
  int turn_rc;
  char turn_err[512];
  int jobs_done; /* background completions drained this session */
} tui_t;
/* --- /models probe state (tui.c drives it, tui_cmd.c reads it) ----------- */

#define AM_MAX 512 /* routers list hundreds; the picker filters as you type */
enum { AM_NONE = 0, AM_RUNNING, AM_OK, AM_FAILED, AM_AUTH };
typedef struct {
  char provider[32];
  char ids[AM_MAX][128];
  int n;
  int state;
  char err[256];
} am_state_t;
extern pthread_mutex_t g_am_mu;
extern am_state_t g_am;
extern volatile int g_am_changed;
extern volatile int g_am_threads;
void am_store(const char *provider, int r, char ids[][128], const char *err);
int obtain_key(tui_t *t, const char *provider, char *out, size_t n,
               int force_ask);

typedef struct {
  int additions;
  int deletions;
  int content_lines;
} diff_stats_t;

/* --- drawing state (defined in tui_draw.c) ------------------------------- */
/* The block currently being flattened, stamped into every dline_t. */
extern int g_dl_blk;
/* Completion popup anchor (set by the layout pass). */
extern int g_comp_y0, g_comp_x0, g_comp_w;

/* How /copy reached the clipboard (shown in the status line). */
#ifdef _WIN32
#define COPY_VIA "clipboard"
#else
#define COPY_VIA "OSC 52"
#endif

/* Modal helpers (tui.c) used by the command surface. */
int picker_run(tui_t *t, const char *title, char items[][128], int n,
               int cur_idx);
int secret_input_run(tui_t *t, const char *title, const char *hint, char *out,
                     size_t n);

/* --- rendering (tui_draw.c) --------------------------------------------- */

/* One drawn input cell (used by input_layout and its callers). */
typedef void (*input_cell_fn)(void *ud, int row, int col, wchar_t wc, int cw);

/* Text column inside the input box (the bar is at column 0). */
#define IN_COL 2
/* Minimum gap between streaming re-renders, in milliseconds. */
#define LIVE_RENDER_MS 50


int vis_cols(const char *s);
void draw_completion(tui_t *t, int y, int x, int bw, int room, int up);
void diff_count_stats(const char *body, diff_stats_t *st);
const char * seat_pulse_dot(const tui_t *t);
int realm_fp_short(char out[9]);
const char * motion_fleet_frame(const tui_t *t);
int ctx_percent(const tui_t *t, long *used);
void fmt_tokens(long n, char *out, size_t sz);
void draw_ctx_bar(char *out, size_t sz, int pct, int pulse_on);
int todo_open_items(const char *todo, int *total);
void build_display(tui_t *t, dlines_t *dl, int width);
int put_wc(WINDOW *win, int y, int col, wchar_t wc, int attrs);
void draw_todo(tui_t *t);
void draw_status(tui_t *t);
void draw_input(tui_t *t);
void dlines_free(dlines_t *dl);
void blocks_init(blocks_t *bs);
block_t * blocks_push(blocks_t *bs);
void blocks_free(blocks_t *bs);
void blocks_clear(blocks_t *bs);
void block_set_title(block_t *b, const char *t);
void block_set_body(block_t *b, const char *s, size_t n);
void block_append_body(block_t *b, const char *s, size_t n);
void block_render_assistant(block_t *b);
void live_begin(tui_t *t);
void live_feed(tui_t *t, const char *text, size_t len);
void live_seal(tui_t *t);
void live_render(tui_t *t);
int live_drip(tui_t *t);
void live_end_cleanup(tui_t *t);
void collapse_open_think(tui_t *t);
int find_tool_block(tui_t *t, const char *id, const char *name, int opening);
void finish_tool_blocks(tui_t *t);
void attach_tool_output_from_session(tui_t *t, block_t *b);
void set_status(tui_t *t, const char *msg);
void set_status_locked(tui_t *t, const char *msg);
void status_idle(tui_t *t);
void tui_lock(tui_t *t);
void tui_unlock(tui_t *t);
void tui_mark_dirty(tui_t *t);
double since_ms(const struct timespec *t0);
long ms_since(const struct timespec *a);
int approval_mode(const tui_t *t);
void approval_label(const tui_t *t, char *out, size_t sz);
void where_label(const char *ws, char *out, size_t sz);
size_t utf8_prev_len(const char *s, size_t len);
int utf8_decode(const char *s, size_t avail, wchar_t *wc, size_t *eaten);
int utf8_width(wchar_t wc);
int utf8_cols(const char *s, size_t n);
size_t utf8_fit_cols(const char *s, size_t n, int max_cols);
char * xstrdup(const char *s);
size_t ansi_skip(const char *s, size_t n);void diff_extract_path(const char *body, const char *fallback, char *out,
                       size_t out_sz);
int draw_ansi_at(WINDOW *win, int y, int x0, int maxw, const char *s,
                 int base_pair, int base_bold, int base_dim);

void tool_arg_summary(const ctl_tool_call_t *call, char *out, size_t out_sz);
char * clean_tool_body(const char *body);
void job_summary_clean(char *dst, size_t n, const char *summary);
void tool_result_view(const char *content, const char **body, size_t *len);
int input_layout(const tui_t *t, input_cell_fn fn, void *ud, int *cur_row,
                 int *cur_col);
void draw_ansi_line(WINDOW *win, int y, int maxw, const char *s, int base_pair,
                    int base_bold, int base_dim);
int dlines_push(dlines_t *dl, const char *text, int pair, int bold, int dim);
void push_wrapped(dlines_t *dl, const char *prefix, const char *body, int width,
                  int pair, int bold, int dim, int ansi);
void push_diff_or_body(dlines_t *dl, const char *body, int width,
                       int default_pair, int expanded, int max_lines,
                       int details_all);
#define msg_is_tool_result cst_message_is_tool_result

/* --- shared helpers (definition site in the parentheses) ---------------- */

void am_check_model(tui_t *t);
int am_models(const char *provider, char out[][128], int max);
void apply_mouse(const tui_t *t);
void approval_label(const tui_t *t, char *out, size_t sz);
int approval_mode(const tui_t *t);
void block_set_body(block_t *b, const char *s, size_t n);
void block_set_title(block_t *b, const char *t);
block_t * blocks_push(blocks_t *bs);
void draw_log_f(tui_t *t);
void draw_status_f(tui_t *t);
void draw_topbar_f(tui_t *t);
void input_erase(tui_t *t, size_t from, size_t to);
void input_insert(tui_t *t, const char *p, size_t n);
void input_set(tui_t *t, const char *s);
void layout_maybe_grow_input(tui_t *t);
const char * money_sym(const char *cur);
void push_system_line(tui_t *t, const char *fmt, ...);
void tui_side_ask_toggle(tui_t *t);
void tui_side_ask_inject(tui_t *t);
int tui_side_ask_submit(tui_t *t); /* send ask_inbuf; 0 ok */
void redraw_all(tui_t *t);
void reload_hist_from_session(tui_t *t);
int run_keys_panel(tui_t *t, int busy, int *quit);
void set_status(tui_t *t, const char *msg);
void set_status_locked(tui_t *t, const char *msg);
double since_ms(const struct timespec *t0);
void start_probe(tui_t *t);
void status_idle(tui_t *t);
void tui_lock(tui_t *t);
void tui_unlock(tui_t *t);
size_t utf8_fit_cols(const char *s, size_t n, int max_cols);
char * xstrdup(const char *s);
char * xstrndup(const char *s, size_t n);

/* slash commands + completion live in tui_cmd.c */
typedef struct slash_cmd slash_cmd_t;
typedef void (*slash_fn)(tui_t *t, char *arg, int *quit);
struct slash_cmd {
  const char *name;
  const char *aliases; /* space separated */
  const char *args;
  const char *desc;
  int busy_ok;
  slash_fn fn;
};
const slash_cmd_t *slash_table(int *n);
const char *slash_desc_i18n(const char *name);
int handle_slash(tui_t *t, const char *line, int *should_quit);
/* A line that really names a slash command (not an absolute file path). */
int tui_is_slash_command(const char *line);
/* The bytes before `cur` are a slash-command prefix worth completing. */
int tui_slash_prefix_ok(const char *line, size_t cur);
void update_completion(tui_t *t);
const slash_cmd_t *accept_completion(tui_t *t);
void refresh_title(tui_t *t);
void refresh_todo(tui_t *t);
void set_approval(tui_t *t, int a);
void cmd_provider(tui_t *t, char *arg, int *quit);
size_t osc52_copy(const char *text, size_t n);
void paste_file_paths(tui_t *t);
void toggle_think(tui_t *t);
void toggle_last_tool(tui_t *t);

#endif /* CST_TUI_INTERNAL_H */
