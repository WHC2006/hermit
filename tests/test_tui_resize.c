/* Resize regression tests:
 * - Dropping old windows during layout/KEY_RESIZE must never wnoutrefresh them
 *   into a freshly resized (smaller) newscr (SIGSEGV inside wnoutrefresh when
 *   an old sidebar at x=242 was refreshed onto a 137-column screen).
 * - Every window recreated by layout() must lie wholly inside stdscr bounds,
 *   including tiny terminals smaller than layout's minimum clamp.
 * - Repeated wide/narrow/tiny transitions across home/session/sidebar/split
 *   modes must repaint cleanly without leaving stale or off-screen windows.
 */
#include "../src/tui.c"
#include <assert.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int nfail = 0;
#define CHECK(cond, msg)                                                      \
  do {                                                                        \
    if (!(cond)) {                                                            \
      fprintf(stderr, "FAIL line %d: %s\n", __LINE__, (msg));                  \
      nfail++;                                                                \
    }                                                                         \
  } while (0)

/* Linker --wrap captures every wnoutrefresh issued from linked code so tests
 * can assert drop_win/layout never push stale child windows into newscr. */
static int g_trace_wnout;
static WINDOW *g_wnout_wins[1024];
static int g_wnout_n;

int __real_wnoutrefresh(WINDOW *w);
int __wrap_wnoutrefresh(WINDOW *w) {
  if (g_trace_wnout && g_wnout_n < (int)(sizeof(g_wnout_wins) / sizeof(g_wnout_wins[0])))
    g_wnout_wins[g_wnout_n++] = w;
  return __real_wnoutrefresh(w);
}

static void trace_reset(void) {
  g_wnout_n = 0;
  g_trace_wnout = 1;
}

static int trace_all_stdscr(void) {
  g_trace_wnout = 0;
  for (int i = 0; i < g_wnout_n; i++)
    if (g_wnout_wins[i] != stdscr)
      return 0;
  return 1;
}

static void check_wins_fit(tui_t *t, const char *label) {
  int sr = 0, sc = 0;
  getmaxyx(stdscr, sr, sc);
  WINDOW *ws[] = {t->header, t->logw,     t->status,    t->input,
                  t->todow,  t->side,     t->ask_log,   t->ask_input};
  for (size_t i = 0; i < sizeof(ws) / sizeof(ws[0]); i++) {
    WINDOW *w = ws[i];
    if (!w)
      continue;
    int by = getbegy(w), bx = getbegx(w);
    int h = getmaxy(w), wd = getmaxx(w);
    if (!(by >= 0 && bx >= 0 && h >= 1 && wd >= 1 && by + h <= sr &&
          bx + wd <= sc)) {
      fprintf(stderr,
              "FAIL (%s) win[%zu]: beg=(%d,%d) max=(%d,%d) outside stdscr=%dx%d\n",
              label, i, by, bx, h, wd, sr, sc);
      nfail++;
    }
  }
}

static void test_drop_offscreen_window(void) {
  WINDOW *old = tui_newwin(40, 40, 0, 250);
  CHECK(old != NULL, "wide screen creates far-right window");
  if (old) {
    werase(old);
    for (int y = 0; y < 10; y++)
      mvwaddstr(old, y, 1, "STALE_GHOST_ROW");
    wnoutrefresh(old);
    doupdate();
  }
  /* Terminal shrinks to 120 columns; old window still starts at x=250. */
  resize_term(40, 120);
  trace_reset();
  drop_win(&old);
  int only_stdscr_or_none = trace_all_stdscr();
  CHECK(old == NULL, "drop_win clears slot for far-offscreen window");
  CHECK(g_wnout_n == 0 && only_stdscr_or_none,
        "drop_win never wnoutrefresh's the deleted window into newscr");
}

static void test_sidebar_shrink_and_modes(tui_t *t, cst_agent_t *agent) {
  (void)agent;
  /* Exact crash geometry from user report: sidebar at x~242, screen shrinks
   * to 137 columns (Konsole drag-resize). */
  resize_term(80, 300);
  t->show_side = 1;
  t->show_side_ask = 0;
  t->show_todo = 0;
  layout(t);
  CHECK(t->side != NULL && getbegx(t->side) > 200,
        "300-col session layout places sidebar past column 200");

  resize_term(76, 137);
  trace_reset();
  layout(t);
  CHECK(trace_all_stdscr(),
        "layout on KEY_RESIZE only refreshes stdscr into newscr (no old wins)");
  clearok(curscr, TRUE);
  redraw_all(t);
  check_wins_fit(t, "137x76 shrink");

  /* Split ask + sidebar toggles on narrow and wide screens. */
  t->show_side_ask = 1;
  for (int i = 0; i < 60; i++) {
    static const int rows_seq[] = {80, 24, 5, 3, 1, 76, 40, 2, 60, 16};
    static const int cols_seq[] = {300, 137, 90, 101, 320, 19, 2, 14, 1, 118};
    int r = rows_seq[i % 10], c = cols_seq[i % 10];
    resize_term(r, c);
    t->show_side = (i % 3) != 0;
    t->show_side_ask = (i % 4) < 2;
    /* Toggle home vs session without reallocating hist storage. */
    int saved_n = t->hist.n;
    if (i % 5 == 0)
      t->hist.n = 0;
    trace_reset();
    layout(t);
    if (!trace_all_stdscr()) {
      fprintf(stderr, "FAIL layout pushed non-stdscr window on iter %d\n", i);
      nfail++;
    }
    g_trace_wnout = 0;
    redraw_all(t);
    check_wins_fit(t, "resize matrix");
    t->hist.n = saved_n;
  }
}

static void test_redraw_before_layout_after_shrink(tui_t *t) {
  resize_term(80, 300);
  t->show_side = 1;
  t->show_side_ask = 0;
  layout(t);
  redraw_all(t);
  CHECK(t->side != NULL && getbegx(t->side) > 200,
        "wide layout places stale sidebar past 200 cols");

  /* Simulate ncurses' SIGWINCH handler shrinking stdscr/newscr before the main
   * loop receives KEY_RESIZE: child windows still hold stale coordinates and a
   * background/timer redraw fires in this window. */
  resize_term(30, 100);
  trace_reset();
  redraw_all(t);
  g_trace_wnout = 0;
  int nr = 0, nc = 0;
  getmaxyx(newscr, nr, nc);
  int stale_staged = 0;
  for (int i = 0; i < g_wnout_n; i++) {
    WINDOW *w = g_wnout_wins[i];
    if (w && (getbegx(w) >= nc || getbegy(w) >= nr)) {
      fprintf(stderr,
              "FAIL redraw before layout staged offscreen win at (%d,%d) on "
              "newscr %dx%d\n",
              getbegy(w), getbegx(w), nr, nc);
      stale_staged++;
    }
  }
  CHECK(stale_staged == 0, "redraw before layout never stages offscreen wins");
  t->show_side = 0;
  layout(t);
  redraw_all(t);
  check_wins_fit(t, "after layout rebuild");
}

static void test_picker_dialog_resize(tui_t *t) {
  resize_term(80, 300);
  layout(t);
  /* Local dialog like pick_from's dlg centered on a wide terminal. */
  WINDOW *dlg = tui_newwin(20, 80, 10, 110);
  CHECK(dlg != NULL, "wide picker dialog created");
  if (!dlg)
    return;
  werase(dlg);
  wnoutrefresh(dlg);
  doupdate();

  /* Narrow shrink puts dlg past the right edge (cols 110..189 > 80). */
  resize_term(24, 80);
  trace_reset();
  drop_win(&dlg);
  CHECK(trace_all_stdscr() && g_wnout_n == 0,
        "picker KEY_RESIZE drop_win does not wnoutrefresh old dialog");
  clearok(curscr, TRUE);
  layout(t);
  redraw_all(t);

  /* Next picker loop iteration creates its replacement dialog. */
  int rows, cols, dw, list_h, dh, dy, dx;
  getmaxyx(stdscr, rows, cols);
  dw = cols - 4 < 80 ? cols - 4 : 80;
  list_h = rows - 10 > 20 ? 20 : rows - 10;
  if (list_h < 1)
    list_h = 1;
  dh = list_h + 5 > rows ? rows : list_h + 5;
  if (dw < 10)
    dw = cols;
  dy = (rows - dh) / 2;
  dx = (cols - dw) / 2;
  dlg = tui_newwin(dh, dw, dy, dx);
  CHECK(dlg != NULL, "replacement picker dialog fits narrow terminal");
  drop_win(&dlg);
}

int main(void) {
  setlocale(LC_ALL, "C.UTF-8");
  setenv("TERM", "xterm-256color", 1);
  FILE *in = tmpfile();
  FILE *out = tmpfile();
  if (!in || !out) {
    fprintf(stderr, "tmpfile failed\n");
    return 1;
  }
  SCREEN *scr = newterm("xterm-256color", out, in);
  if (!scr) {
    fprintf(stderr, "newterm failed\n");
    return 1;
  }
  set_term(scr);
  resize_term(80, 300);
  theme_init();

  char dir[] = "/tmp/cst-tui-resize-XXXXXX";
  if (!mkdtemp(dir)) {
    perror("mkdtemp");
    return 1;
  }
  char sess[1200];
  snprintf(sess, sizeof(sess), "%s/s.jsonl", dir);
  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", dir);
  snprintf(cfg.session_path, sizeof(cfg.session_path), "%s", sess);
  snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:1/v1");
  snprintf(cfg.model, sizeof(cfg.model), "mock-model");
  snprintf(cfg.provider, sizeof(cfg.provider), "openai");
  cfg.protocol = CST_PROTO_NATIVE_EOS;
  cfg.max_steps = 1;
  cfg.headless = 1;
  cfg.auto_approve = 1;
  cfg.approval = CST_APPROVAL_YOLO;
  cst_agent_t *agent = cst_agent_create(&cfg);
  CHECK(agent != NULL, "minimal agent created");

  tui_t t;
  memset(&t, 0, sizeof(t));
  blocks_init(&t.hist);
  t.agent = agent;
  t.mouse_on = 0;
  block_t *b = blocks_push(&t.hist);
  b->kind = BLK_USER;
  block_set_title(b, "hello");
  block_set_body(b, "hello world", strlen("hello world"));

  test_drop_offscreen_window();
  test_sidebar_shrink_and_modes(&t, agent);
  test_redraw_before_layout_after_shrink(&t);
  test_picker_dialog_resize(&t);

  free_windows(&t);
  blocks_free(&t.hist);
  if (agent)
    cst_agent_destroy(agent);
  endwin();
  delscreen(scr);
  fclose(in);
  fclose(out);

  char cmdpath[1300];
  const char *suffixes[] = {".task-v2.json", ".jsonl", ""};
  for (size_t i = 0; i < 3; i++) {
    snprintf(cmdpath, sizeof(cmdpath), "%s%s", sess, suffixes[i]);
    remove(cmdpath);
  }
  rmdir(dir);

  if (nfail) {
    fprintf(stderr, "test_tui_resize: %d FAIL\n", nfail);
    return 1;
  }
  fprintf(stderr, "test_tui_resize: OK\n");
  return 0;
}
