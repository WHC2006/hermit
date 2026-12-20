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
#include "os_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <process.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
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
  /* Background jobs are threads inside this process. Returning would run
   * lb_shell_free and join them; `_exit` ends the slave the way a finished
   * `sh -c` should, and the capture parent then reaps leftover writers. */
  fflush(NULL);
  _exit(code);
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
  /* Keep sandbox/isolation: capture in a child so the agent stays out of
   * the cage. The parent owns the same timeout / cap / leftover-child
   * rules as os_run_capture_ex, because the APK cannot self-exec hermit. */
  if (max_out == 0)
    max_out = 512 * 1024;
  int pipefd[2];
  if (pipe(pipefd) != 0)
    return -1;
  (void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
  (void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return -1;
  }
  if (pid == 0) {
    setpgid(0, 0);
    close(pipefd[0]);
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      close(devnull);
    }
    dup2(pipefd[1], STDOUT_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    if (pipefd[1] > 2)
      close(pipefd[1]);
    if (cwd && cwd[0] && chdir(cwd) != 0) {
      const char *msg = "chdir failed\n";
      (void)write(STDERR_FILENO, msg, strlen(msg));
      _exit(127);
    }
    lb_shell_t *sh = lb_shell_new(NULL);
    if (!sh)
      _exit(1);
    int code = 1;
    int rc = lb_shell_run_fds(sh, cmd, STDIN_FILENO, STDOUT_FILENO,
                              STDERR_FILENO, &code);
    /* Do not lb_shell_free: that joins in-process background jobs. */
    fflush(NULL);
    _exit(rc != 0 ? 1 : (code & 0xff));
  }
  setpgid(pid, pid);
  close(pipefd[1]);
  size_t cap = 4096, len = 0;
  char *buf = malloc(cap);
  if (!buf) {
    close(pipefd[0]);
    kill(-pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return -1;
  }
  buf[0] = 0;
  int truncated = 0, killed = 0;
  int status = 0, reaped = 0, bg_killed = 0;
  double reaped_at = 0, killed_at = 0;
  int timeout_s = os_run_timeout_effective();
  double deadline = timeout_s > 0 ? os_now_ms() + timeout_s * 1000.0 : 0;
  for (;;) {
    struct pollfd pfd = {pipefd[0], POLLIN, 0};
    int pr = poll(&pfd, 1, 100);
    if (pr < 0 && errno != EINTR)
      break;
    if (pr > 0) {
      char tmp[4096];
      ssize_t n = read(pipefd[0], tmp, sizeof(tmp));
      if (n == 0)
        break;
      if (n > 0) {
        os_cap_append(&buf, &len, &cap, max_out, tmp, (size_t)n, &truncated);
        os_observe_output(tmp, (size_t)n);
      } else if (errno != EINTR && errno != EAGAIN)
        break;
    }
    double now = os_now_ms();
    if (!reaped && waitpid(pid, &status, WNOHANG) == pid) {
      reaped = 1;
      reaped_at = now;
    }
    if (reaped && !killed && !bg_killed && now - reaped_at > 1000) {
      kill(-pid, SIGKILL);
      bg_killed = 1;
      killed_at = now;
    }
    if (!reaped && !killed &&
        (os_cancel_requested() || (deadline > 0 && now > deadline))) {
      killed = os_cancel_requested() ? 2 : 1;
      killed_at = now;
      kill(-pid, SIGTERM);
    }
    if (killed && !reaped && now - killed_at > 1000)
      kill(-pid, SIGKILL);
    if ((killed || bg_killed) && now - killed_at > 3000)
      break;
  }
  close(pipefd[0]);
  if (pid > 0 && !reaped) {
    if (killed)
      kill(-pid, SIGKILL);
    waitpid(pid, &status, 0);
  }
  if (truncated)
    os_cap_note(&buf, &len, &cap, "\n...(output truncated)\n");
  if (bg_killed)
    os_cap_note(&buf, &len, &cap,
                "\n[cst: background processes left running were stopped]\n");
  r->out = buf;
  r->out_len = len;
  r->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
  if (killed == 1) {
    char note[96];
    snprintf(note, sizeof(note), "\n[cst: killed after %ds timeout]\n",
             os_run_timeout_effective());
    os_cap_note(&r->out, &r->out_len, &cap, note);
    r->exit_code = 124;
  } else if (killed == 2) {
    os_cap_note(&r->out, &r->out_len, &cap, "\n[cst: cancelled]\n");
    r->exit_code = 130;
  }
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
