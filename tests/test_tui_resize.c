/* Resize regression tests:
 * - drop_win must delete old windows without wnoutrefresh'ing them into newscr
 *   (on KEY_RESIZE after a shrink, old windows still carry old coordinates and
 *   refreshing them caused SIGSEGV inside wnoutrefresh when a sidebar at x=242
 *   met a 137-column newscr). Verified via newscr cell contents, no --wrap flag
 *   (TinyCC does not support --wrap).
 * - tui_stage_win stages in-bounds windows (clears their touched flag via
 *   wnoutrefresh) and skips stale windows whose origin lies outside newscr.
 * - Every window recreated by layout() lies wholly inside stdscr bounds,
 *   including tiny terminals smaller than layout's minimum clamp.
 */
#include "../src/tui.c"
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

static chtype newscr_ch(int y, int x) {
  return mvwinch(newscr, y, x) & A_CHARTEXT;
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

static void test_stage_win_bounds(void) {
  resize_term(60, 120);
  WINDOW *inb = tui_newwin(5, 20, 1, 1);
  CHECK(inb != NULL, "in-bounds test window created");
  if (inb) {
    touchwin(inb);
    CHECK(is_wintouched(inb), "in-bounds window starts touched");
    tui_stage_win(inb);
    CHECK(!is_wintouched(inb),
          "tui_stage_win stages in-bounds window via wnoutrefresh");
    drop_win(&inb);
  }

  /* Stale sidebar allocated on a 300-col screen while newscr is now 100 cols:
   * tui_stage_win must return without calling wnoutrefresh on it. */
  resize_term(60, 300);
  WINDOW *off = newwin(5, 20, 1, 250);
  resize_term(60, 100);
  CHECK(off != NULL, "offscreen-origin stale window allocated");
  if (off) {
    touchwin(off);
    CHECK(is_wintouched(off), "offscreen window starts touched");
    tui_stage_win(off);
    CHECK(is_wintouched(off),
          "tui_stage_win skips window whose begx is past newscr width");
    delwin(off);
  }
}

static void test_drop_win_no_newscr_write(void) {
  resize_term(40, 120);
  /* Place a known string in newscr via stdscr. */
  werase(stdscr);
  mvwaddstr(stdscr, 3, 3, "KEEP_ME");
  wnoutrefresh(stdscr);
  CHECK(newscr_ch(3, 3) == (chtype)'K', "sentinel staged into newscr");

  /* Stale overlapping window with a completely different fill. */
  WINDOW *old_vis = newwin(10, 20, 0, 0);
  CHECK(old_vis != NULL, "overlapping stale window created");
  if (old_vis) {
    for (int y = 0; y < 10; y++)
      mvwaddch(old_vis, y, 3, 'X');
    drop_win(&old_vis);
    CHECK(old_vis == NULL, "drop_win clears window slot");
    CHECK(newscr_ch(3, 3) == (chtype)'K' && newscr_ch(3, 4) == (chtype)'E',
          "drop_win does not wnoutrefresh stale window over newscr");
  }

  /* Far-offscreen stale window after a shrink from a wide terminal. */
  resize_term(40, 300);
  WINDOW *old = tui_newwin(40, 40, 0, 250);
  CHECK(old != NULL, "wide screen creates far-right window");
  if (old) {
    for (int y = 0; y < 10; y++)
      mvwaddstr(old, y, 1, "STALE_GHOST_ROW");
    wnoutrefresh(old);
    doupdate();
  }
  resize_term(40, 120); /* shrinks newscr; old still starts at x=250 */
  drop_win(&old);       /* old code crashed inside wnoutrefresh here */
  CHECK(old == NULL, "drop_win clears far-offscreen window without crashing");
}

static void test_sidebar_shrink_and_modes(tui_t *t) {
  resize_term(80, 300);
  t->show_side = 1;
  t->show_side_ask = 0;
  t->show_todo = 0;
  layout(t);
  CHECK(t->side != NULL && getbegx(t->side) > 200,
        "300-col session layout places sidebar past column 200");

  resize_term(76, 137);
  layout(t);
  clearok(curscr, TRUE);
  redraw_all(t);
  check_wins_fit(t, "137x76 shrink");

  t->show_side_ask = 1;
  for (int i = 0; i < 60; i++) {
    static const int rows_seq[] = {80, 24, 5, 3, 1, 76, 40, 2, 60, 16};
    static const int cols_seq[] = {300, 137, 90, 101, 320, 19, 2, 14, 1, 118};
    int r = rows_seq[i % 10], c = cols_seq[i % 10];
    resize_term(r, c);
    t->show_side = (i % 3) != 0;
    t->show_side_ask = (i % 4) < 2;
    int saved_n = t->hist.n;
    if (i % 5 == 0)
      t->hist.n = 0;
    layout(t);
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

  /* SIGWINCH shrinks newscr before KEY_RESIZE triggers layout(): stale window
   * origin is outside newscr and redraw_all in this window must be safe. */
  resize_term(30, 100);
  if (t->side) {
    touchwin(t->side);
    tui_stage_win(t->side);
    CHECK(is_wintouched(t->side),
          "stale sidebar origin outside shrunk newscr stays unstaged");
  }
  redraw_all(t);
  t->show_side = 0;
  layout(t);
  redraw_all(t);
  check_wins_fit(t, "after layout rebuild");
}

static void test_picker_dialog_resize(tui_t *t) {
  resize_term(80, 300);
  layout(t);
  WINDOW *dlg = tui_newwin(20, 80, 10, 110);
  CHECK(dlg != NULL, "wide picker dialog created");
  if (!dlg)
    return;
  werase(dlg);
  wnoutrefresh(dlg);
  doupdate();

  resize_term(24, 80); /* dlg begx=110 is past 80 columns */
  drop_win(&dlg);
  clearok(curscr, TRUE);
  layout(t);
  redraw_all(t);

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

  test_stage_win_bounds();
  test_drop_win_no_newscr_write();
  test_sidebar_shrink_and_modes(&t);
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
