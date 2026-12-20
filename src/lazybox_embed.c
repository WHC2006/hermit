/* Optional static link of liblazybox for single-file run_shell + PTY slave.
 *
 * When CST_HAS_LAZYBOX is defined, hermit can:
 *   - answer `hermit --lazybox-sh …` via lb_dispatch_main (PTY slave / multicall)
 *   - run non-interactive shell commands through lb_shell_capture in a child
 *
 * Interactive job control stays out of the agent process: PTY still forks/execs
 * this same binary as the slave. */
#include "cst_lazybox.h"

#ifdef CST_HAS_LAZYBOX
#include "lazybox.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

int hermit_lazybox_dispatch(int argc, char **argv) {
  /* argv[0] is hermit; argv[1] is --lazybox-sh. Forward as a lazybox `sh`
   * multicall so interactive PTY and `sh -c` share one entry. */
  if (argc < 2)
    return 2;
  int n = argc - 1;
  char **av = calloc((size_t)n + 1, sizeof(char *));
  if (!av)
    return 1;
  av[0] = "sh";
  for (int i = 2; i < argc; i++)
    av[i - 1] = argv[i];
  int code = lb_dispatch_main(n, av);
  free(av);
  return code;
}

int hermit_lazybox_self_path(char *out, size_t out_sz) {
  return os_exe_path(out, out_sz);
}

int hermit_lazybox_run_c(const char *cwd, const char *cmd, size_t max_out,
                         os_run_result_t *r) {
  if (!r || !cmd)
    return -1;
  memset(r, 0, sizeof(*r));
#ifndef _WIN32
  /* Keep sandbox/isolation: capture in a child so the agent stays out of cage. */
  int pipefd[2];
  if (pipe(pipefd) != 0)
    return -1;
  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return -1;
  }
  if (pid == 0) {
    close(pipefd[0]);
    if (cwd && cwd[0] && chdir(cwd) != 0) {
      const char *msg = "chdir failed\n";
      (void)write(pipefd[1], msg, strlen(msg));
      _exit(127);
    }
    lb_shell_t *sh = lb_shell_new(NULL);
    if (!sh)
      _exit(1);
    lb_capture_result_t cap;
    memset(&cap, 0, sizeof(cap));
    int rc = lb_shell_capture(sh, cmd, NULL, max_out, &cap);
    if (rc == 0 && cap.text && cap.len)
      (void)write(pipefd[1], cap.text, cap.len);
    int code = rc != 0 ? 1 : cap.exit_code;
    lb_capture_result_free(&cap);
    lb_shell_free(sh);
    close(pipefd[1]);
    _exit(code & 0xff);
  }
  close(pipefd[1]);
  size_t cap = max_out ? max_out : (512 * 1024);
  char *buf = malloc(cap + 1);
  size_t n = 0;
  if (buf) {
    for (;;) {
      if (n >= cap)
        break;
      ssize_t k = read(pipefd[0], buf + n, cap - n);
      if (k <= 0)
        break;
      n += (size_t)k;
    }
    buf[n] = 0;
  }
  close(pipefd[0]);
  int st = 0;
  waitpid(pid, &st, 0);
  r->out = buf;
  r->out_len = n;
  r->exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
  return 0;
#else
  /* Windows: exec self --lazybox-sh -c via the existing capture path. */
  char self[OS_PATH_MAX];
  if (hermit_lazybox_self_path(self, sizeof(self)) != 0)
    return -1;
  const char *argv[6];
  int i = 0;
  argv[i++] = self;
  argv[i++] = "--lazybox-sh";
  argv[i++] = "-c";
  argv[i++] = cmd;
  argv[i] = NULL;
  return os_run_capture_ex(cwd, argv, max_out, r, NULL, NULL);
#endif
}

#else /* !CST_HAS_LAZYBOX */

int hermit_lazybox_dispatch(int argc, char **argv) {
  (void)argc;
  (void)argv;
  fprintf(stderr, "hermit: built without embedded lazybox\n");
  return 1;
}

int hermit_lazybox_self_path(char *out, size_t out_sz) {
  (void)out;
  (void)out_sz;
  return -1;
}

int hermit_lazybox_run_c(const char *cwd, const char *cmd, size_t max_out,
                         os_run_result_t *r) {
  (void)cwd;
  (void)cmd;
  (void)max_out;
  (void)r;
  return -1;
}

#endif
