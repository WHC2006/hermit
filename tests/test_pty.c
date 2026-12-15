/* Interactive PTY: Hermit owns the master; a shell is spawned on the slave. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_pty.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cst_test_util.h"

static int nfail;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

typedef struct {
  char buf[65536];
  size_t len;
  int exited;
  int exit_code;
  char id[32];
} cap_t;

static void on_out(const char *id, const char *data, size_t n, void *ud) {
  cap_t *c = ud;
  (void)id;
  if (!c || !data || !n)
    return;
  if (c->len + n >= sizeof(c->buf))
    n = sizeof(c->buf) - 1 - c->len;
  memcpy(c->buf + c->len, data, n);
  c->len += n;
  c->buf[c->len] = 0;
}

static void on_pty_exit(const char *id, int code, void *ud) {
  cap_t *c = ud;
  (void)id;
  if (!c)
    return;
  c->exited = 1;
  c->exit_code = code;
}

static int wait_for(cap_t *c, const char *needle, int ms) {
  double t0 = os_now_ms();
  while (os_now_ms() - t0 < (double)ms) {
    if (needle && c->buf[0] && strstr(c->buf, needle))
      return 0;
    if (!needle && c->exited)
      return 0;
    usleep(20000);
  }
  return -1;
}

int main(void) {
  char shell[OS_PATH_MAX];
  EXPECT(cst_pty_resolve_shell(shell, sizeof(shell)) == 0, "resolve shell");
  printf("test_pty: shell=%s\n", shell);

  char ws[256];
  if (test_tmpdir(ws, sizeof(ws), "cst-pty-test") != 0) {
    perror("tmpdir");
    return 1;
  }

  cap_t cap;
  memset(&cap, 0, sizeof(cap));
  cst_pty_hooks_t hooks = {on_out, on_pty_exit, &cap};
  cst_pty_set_hooks(&hooks);

  cst_pty_open_opts_t opts;
  memset(&opts, 0, sizeof(opts));
  opts.cwd = ws;
  opts.cols = 80;
  opts.rows = 24;
  char id[32] = "", got_shell[OS_PATH_MAX] = "", err[192] = "";
  EXPECT(cst_pty_open(&opts, id, sizeof(id), got_shell, sizeof(got_shell), err,
                      sizeof(err)) == 0,
         err[0] ? err : "open");
  EXPECT(id[0] != 0, "id assigned");
  EXPECT(cst_pty_alive(id), "alive after open");
  EXPECT(cst_pty_count() == 1, "one session");
  snprintf(cap.id, sizeof(cap.id), "%s", id);

  /* Drive a simple command; a login banner may precede the echo. */
  const char *cmd = "printf 'PTY_MARK_%s\\n' ok; exit\n";
  EXPECT(cst_pty_write(id, cmd, strlen(cmd)) == 0, "write");
  EXPECT(wait_for(&cap, "PTY_MARK_ok", 5000) == 0, "saw marker");
  EXPECT(wait_for(&cap, NULL, 5000) == 0, "child exited");

  /* Closed sessions are gone; a second close fails. */
  EXPECT(cst_pty_count() == 0 || !cst_pty_alive(id), "gone after exit");
  cst_pty_close(id); /* idempotent-ish: may already be reaped */

  /* Resize on a fresh session. */
  memset(&cap, 0, sizeof(cap));
  EXPECT(cst_pty_open(&opts, id, sizeof(id), NULL, 0, err, sizeof(err)) == 0,
         "reopen");
  EXPECT(cst_pty_resize(id, 100, 30) == 0, "resize");
  EXPECT(cst_pty_write(id, "exit\n", 5) == 0, "exit write");
  wait_for(&cap, NULL, 5000);
  cst_pty_close_all();
  EXPECT(cst_pty_count() == 0, "all closed");

  cst_pty_set_hooks(NULL);
  if (test_rmrf(ws) != 0)
    fprintf(stderr, "warning: cleanup failed\n");
  if (nfail) {
    fprintf(stderr, "test_pty: %d failed\n", nfail);
    fprintf(stderr, "captured (%zu): %.*s\n", cap.len, (int)cap.len, cap.buf);
    return 1;
  }
  printf("test_pty: OK\n");
  return 0;
}
