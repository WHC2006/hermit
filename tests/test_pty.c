/* Interactive PTY: Hermit owns the master; the embedded lazybox shell is
 * spawned on the slave, output is offset-addressed, and replay lets a
 * detached terminal catch up. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_pty.h"
#include "cst_lazybox.h"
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
  unsigned long long expect_offset;
  int offset_bad;
  size_t max_chunk;
  int chunks;
} cap_t;

static void on_out(const char *id, const char *data, size_t n,
                   unsigned long long offset, void *ud) {
  cap_t *cap = ud;
  (void)id;
  if (!cap || !data || !n)
    return;
  if (offset != cap->expect_offset)
    cap->offset_bad = 1;
  cap->expect_offset = offset + n;
  cap->chunks++;
  if (n > cap->max_chunk)
    cap->max_chunk = n;
  if (cap->len + n >= sizeof(cap->buf))
    n = sizeof(cap->buf) - 1 - cap->len;
  memcpy(cap->buf + cap->len, data, n);
  cap->len += n;
  cap->buf[cap->len] = 0;
}

static void on_pty_exit(const char *id, int code, void *ud) {
  cap_t *cap = ud;
  (void)id;
  if (!cap)
    return;
  cap->exited = 1;
  cap->exit_code = code;
}

static int wait_for(cap_t *cap, const char *needle, int ms) {
  double t0 = os_now_ms();
  while (os_now_ms() - t0 < (double)ms) {
    if (needle && cap->buf[0] && strstr(cap->buf, needle))
      return 0;
    if (!needle && cap->exited)
      return 0;
    usleep(20000);
  }
  return -1;
}

int main(int argc, char **argv) {
  /* This test binary doubles as its own `--lazybox-sh` slave so the PTY can
   * exercise the real self-exec embedded lazybox path without building the
   * full hermit binary first. */
  if (argc >= 2 && !strcmp(argv[1], "--lazybox-sh"))
    return hermit_lazybox_dispatch(argc, argv);

  char shell[OS_PATH_MAX], interpreter[16] = "", err[192] = "";
  int embedded = 0;
  EXPECT(cst_pty_resolve_shell_ex(shell, sizeof(shell), &embedded, interpreter,
                                  sizeof(interpreter), err, sizeof(err)) == 0,
         err[0] ? err : "resolve shell");
  printf("test_pty: shell=%s interpreter=%s embedded=%d\n", shell, interpreter,
         embedded);
  EXPECT(interpreter[0] != 0, "resolve reports an interpreter kind");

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
  char id[32] = "", got_shell[OS_PATH_MAX] = "";
  EXPECT(cst_pty_open(&opts, id, sizeof(id), got_shell, sizeof(got_shell), err,
                      sizeof(err)) == 0,
         err[0] ? err : "open");
  EXPECT(id[0] != 0, "id assigned");
  EXPECT(cst_pty_alive(id), "alive after open");
  EXPECT(cst_pty_count() == 1, "one session");
  snprintf(cap.id, sizeof(cap.id), "%s", id);

  cst_pty_info_t info;
  memset(&info, 0, sizeof(info));
  EXPECT(cst_pty_info(id, &info) == 0, "session metadata");
  EXPECT(!strcmp(info.interpreter, interpreter),
         "session interpreter matches resolution");
  EXPECT(!strcmp(info.cwd, ws), "session cwd matches request");
  EXPECT(info.cols == 80 && info.rows == 24, "session geometry");
  EXPECT(info.embedded == embedded, "embedded flag matches resolution");
  cst_pty_info_t list[4];
  EXPECT(cst_pty_list(list, 4) == 1 && !strcmp(list[0].id, id),
         "session listed");

  /* Let the interactive shell take over the tty before typing. */
  usleep(300000);
  const char *cmd = "printf 'PTY_MARK_%s\\n' ok; exit\n";
  EXPECT(cst_pty_write(id, cmd, strlen(cmd)) == 0, "write");
  EXPECT(wait_for(&cap, "PTY_MARK_ok", 5000) == 0, "saw marker");
  EXPECT(wait_for(&cap, NULL, 5000) == 0, "child exited");
  EXPECT(!cap.offset_bad, "output offsets stay contiguous");
  EXPECT(cap.max_chunk <= 16384, "output chunks are bounded");
  EXPECT(cap.exited && cap.exit_code == 0, "exit callback reports 0");

  /* There is output to replay while the session is still retained as exited. */
  memset(&info, 0, sizeof(info));
  EXPECT(cst_pty_info(id, &info) == 0 && info.total_bytes > 0,
         "total bytes recorded");
  {
    char *replay = NULL;
    size_t rlen = 0;
    unsigned long long roff = 0, next = 0;
    int reset = 0;
    cst_pty_info_t ai;
    memset(&ai, 0, sizeof(ai));
    EXPECT(cst_pty_attach(id, 0, 0, &replay, &rlen, &roff, &next, &reset, &ai) ==
               0,
           "attach without offset");
    EXPECT(reset == 1, "full attach asks the view to reset");
    EXPECT(rlen > 0 && replay && strstr(replay, "PTY_MARK_ok") != NULL,
           "replay contains earlier output");
    EXPECT(roff + (unsigned long long)rlen == next, "replay spans to next offset");
    EXPECT(ai.exited && ai.exit_code == 0, "attach reports exited metadata");
    free(replay);
    replay = NULL;
    EXPECT(cst_pty_attach(id, (long long)next, 1, &replay, &rlen, &roff, &next,
                          &reset, &ai) == 0,
           "attach at head");
    EXPECT(rlen == 0 && reset == 0, "nothing new at head");
    EXPECT(next == (unsigned long long)info.total_bytes, "head offset stable");
    free(replay);
    replay = NULL;
    EXPECT(cst_pty_attach(id, 0, 1, &replay, &rlen, &roff, &next, &reset, &ai) ==
               0,
           "attach from zero");
    EXPECT(reset == 0 && roff == 0 && replay && strstr(replay, "PTY_MARK_ok"),
           "offset attach replays from zero without reset");
    free(replay);
  }

  EXPECT(cst_pty_count() == 0 || !cst_pty_alive(id), "gone after exit");
  cst_pty_close(id); /* idempotent-ish: may already be reaped */

  /* Resize and robust close while a child process group is still running. */
  memset(&cap, 0, sizeof(cap));
  cst_pty_set_hooks(&hooks);
  EXPECT(cst_pty_open(&opts, id, sizeof(id), NULL, 0, err, sizeof(err)) == 0,
         "reopen");
  EXPECT(cst_pty_resize(id, 100, 30) == 0, "resize");
  memset(&info, 0, sizeof(info));
  EXPECT(cst_pty_info(id, &info) == 0 && info.cols == 100 && info.rows == 30,
         "resize reflected in metadata");
  const char *sleeper = "sleep 30 & wait\n";
  EXPECT(cst_pty_write(id, sleeper, strlen(sleeper)) == 0, "start sleeper");
  usleep(150000);
  double t0 = os_now_ms();
  EXPECT(cst_pty_close(id) == 0, "close running session");
  double took = os_now_ms() - t0;
  EXPECT(took < 3000, "close does not hang on child process group");
  EXPECT(cst_pty_count() == 0, "session slot released");
  EXPECT(!cst_pty_alive(id), "closed session not alive");

  /* A fresh session still works after close (replay ring and hooks intact). */
  memset(&cap, 0, sizeof(cap));
  EXPECT(cst_pty_open(&opts, id, sizeof(id), NULL, 0, err, sizeof(err)) == 0,
         "reopen after close");
  EXPECT(cst_pty_write(id, "echo AFTER_CLOSE_OK\n", 21) == 0, "write after close");
  EXPECT(wait_for(&cap, "AFTER_CLOSE_OK", 5000) == 0, "shell works after close");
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
