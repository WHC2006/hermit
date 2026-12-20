/* Interactive PTY: Hermit owns the master; lazybox (or a fallback shell) is
 * spawned on the slave. See include/cst_pty.h and docs/webui.md. */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "cst_pty.h"
#include "cst_lazybox.h"
#include "os_compat.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#endif

#define PTY_MAX 8
#define PTY_ID_LEN 16
#define PTY_OUT_CHUNK 4096

typedef struct pty_sess {
  char id[PTY_ID_LEN];
  char shell[OS_PATH_MAX];
  int alive;
  int cols, rows;
  pthread_t reader;
  int reader_started;
#ifdef _WIN32
  void *proc;     /* HANDLE */
  void *job;      /* HANDLE */
  void *hpc;      /* HPCON */
  void *in_w;     /* write end → console input */
  void *out_r;    /* read end ← console output */
#else
  int master;
  pid_t pid;
#endif
} pty_sess_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pty_sess_t g_sess[PTY_MAX];
static unsigned g_next_id;
static cst_pty_hooks_t g_hooks;

#ifdef _WIN32
#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif
typedef VOID *HPCON;
typedef HRESULT(WINAPI *CreatePseudoConsole_fn)(COORD, HANDLE, HANDLE, DWORD,
                                                HPCON *);
typedef void(WINAPI *ClosePseudoConsole_fn)(HPCON);
typedef HRESULT(WINAPI *ResizePseudoConsole_fn)(HPCON, COORD);

static CreatePseudoConsole_fn g_CreatePseudoConsole;
static ClosePseudoConsole_fn g_ClosePseudoConsole;
static ResizePseudoConsole_fn g_ResizePseudoConsole;
static int g_conpty_tried;

static int conpty_load(void) {
  if (g_conpty_tried)
    return g_CreatePseudoConsole ? 0 : -1;
  g_conpty_tried = 1;
  HMODULE k = GetModuleHandleW(L"kernel32.dll");
  if (!k)
    k = LoadLibraryW(L"kernel32.dll");
  if (!k)
    return -1;
  /* Cast through void(*)(void) like os_win.c: mingw -Werror=cast-function-type
   * rejects a direct FARPROC → typed-fn conversion. */
  g_CreatePseudoConsole = (CreatePseudoConsole_fn)(void (*)(void))GetProcAddress(
      k, "CreatePseudoConsole");
  g_ClosePseudoConsole = (ClosePseudoConsole_fn)(void (*)(void))GetProcAddress(
      k, "ClosePseudoConsole");
  g_ResizePseudoConsole = (ResizePseudoConsole_fn)(void (*)(void))GetProcAddress(
      k, "ResizePseudoConsole");
  return g_CreatePseudoConsole && g_ClosePseudoConsole && g_ResizePseudoConsole
             ? 0
             : -1;
}
#endif

void cst_pty_set_hooks(const cst_pty_hooks_t *hooks) {
  pthread_mutex_lock(&g_mu);
  if (hooks)
    g_hooks = *hooks;
  else
    memset(&g_hooks, 0, sizeof(g_hooks));
  pthread_mutex_unlock(&g_mu);
}

static int file_exists_x(const char *p) {
#ifdef _WIN32
  DWORD a = GetFileAttributesA(p);
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
  return access(p, X_OK) == 0;
#endif
}

static int is_multicall_base(const char *base) {
  return base && (strncmp(base, "lazybox", 7) == 0 ||
                  strncmp(base, "busybox", 7) == 0);
}

static int is_hermit_embed_shell(const char *base) {
  /* Basename only — path components like …/hermit/tests/… must not match. */
  return base && (strncmp(base, "hermit", 6) == 0 ||
                  strncmp(base, "cst-agent", 9) == 0);
}

#ifdef CST_HAS_LAZYBOX
/* The APK cannot exec itself: its image is app_process, not hermit. On
 * Android the PTY child therefore calls the linked lazybox interpreter in
 * process; desktop single-file builds keep exec'ing self. PTY_EMBED=1 forces
 * the same in-process path so it can be tested on a desktop host. */
static int pty_embedded_wanted(void) {
  const char *env = hermit_getenv("PTY_SHELL");
  if (env && env[0])
    return 0;
#if defined(__ANDROID__)
  return 1;
#else
  const char *force = hermit_getenv("PTY_EMBED");
  return force && strcmp(force, "1") == 0;
#endif
}
#endif

static const char *path_base(const char *p) {
  const char *s = strrchr(p, '/');
#ifdef _WIN32
  const char *s2 = strrchr(p, '\\');
  if (s2 && (!s || s2 > s))
    s = s2;
#endif
  return s ? s + 1 : p;
}

int cst_pty_resolve_shell(char *out, size_t out_sz) {
  if (!out || out_sz < 2)
    return -1;
  const char *env = hermit_getenv("PTY_SHELL");
  if (env && env[0]) {
    snprintf(out, out_sz, "%s", env);
    return 0;
  }
#ifdef CST_HAS_LAZYBOX
  if (pty_embedded_wanted()) {
    /* App process image is not hermit; spawn_posix() runs the linked
     * interpreter in the forked child. Report the shell users expect. */
    snprintf(out, out_sz, "%s", "lazybox");
    return 0;
  }
  /* Single-file: PTY slave is this binary (`hermit --lazybox-sh`). */
  if (os_exe_path(out, out_sz) == 0) {
    const char *base = path_base(out);
    if (is_hermit_embed_shell(base))
      return 0;
  }
#endif
  char dir[OS_PATH_MAX];
  if (os_exe_dir(dir, sizeof(dir)) == 0) {
    char cand[OS_PATH_MAX];
#ifdef _WIN32
    static const char *const bundled[] = {"lazybox.exe", "busybox.exe"};
#else
    static const char *const bundled[] = {"lazybox", "busybox"};
#endif
    for (size_t i = 0; i < sizeof(bundled) / sizeof(bundled[0]); i++) {
      if (os_path_join(cand, sizeof(cand), dir, bundled[i]) == 0 &&
          file_exists_x(cand)) {
        snprintf(out, out_sz, "%s", cand);
        return 0;
      }
    }
  }
#ifdef _WIN32
  if (file_exists_x("lazybox.exe")) {
    snprintf(out, out_sz, "%s", "lazybox.exe");
    return 0;
  }
#else
  /* Prefer lazybox on PATH before falling back to /bin/sh. */
  {
    const char *path = getenv("PATH");
    if (path && path[0]) {
      char chunk[OS_PATH_MAX];
      const char *p = path;
      while (*p) {
        const char *colon = strchr(p, ':');
        size_t n = colon ? (size_t)(colon - p) : strlen(p);
        if (n > 0 && n < sizeof(chunk)) {
          memcpy(chunk, p, n);
          chunk[n] = 0;
          char cand[OS_PATH_MAX];
          if (os_path_join(cand, sizeof(cand), chunk, "lazybox") == 0 &&
              file_exists_x(cand)) {
            snprintf(out, out_sz, "%s", cand);
            return 0;
          }
        }
        if (!colon)
          break;
        p = colon + 1;
      }
    }
  }
#endif
  return os_resolve_shell(out, out_sz);
}

static void emit_out(const char *id, const char *data, size_t n) {
  cst_pty_hooks_t h;
  pthread_mutex_lock(&g_mu);
  h = g_hooks;
  pthread_mutex_unlock(&g_mu);
  if (h.on_out && n)
    h.on_out(id, data, n, h.userdata);
}

static void emit_exit(const char *id, int code) {
  cst_pty_hooks_t h;
  pthread_mutex_lock(&g_mu);
  h = g_hooks;
  pthread_mutex_unlock(&g_mu);
  if (h.on_exit)
    h.on_exit(id, code, h.userdata);
}

static pty_sess_t *find_locked(const char *id) {
  if (!id || !id[0])
    return NULL;
  for (int i = 0; i < PTY_MAX; i++) {
    if (g_sess[i].alive && strcmp(g_sess[i].id, id) == 0)
      return &g_sess[i];
  }
  return NULL;
}

static pty_sess_t *alloc_locked(void) {
  for (int i = 0; i < PTY_MAX; i++) {
    if (!g_sess[i].alive && !g_sess[i].reader_started)
      return &g_sess[i];
  }
  return NULL;
}

static void mint_id_locked(char *id, size_t n) {
  snprintf(id, n, "p%u", ++g_next_id);
}

#ifdef _WIN32
static void sess_kill_win(pty_sess_t *s) {
  if (s->proc) {
    TerminateProcess((HANDLE)s->proc, 1);
  }
  if (s->job) {
    TerminateJobObject((HANDLE)s->job, 1);
  }
}

static void sess_close_handles_win(pty_sess_t *s) {
  if (s->in_w) {
    CloseHandle((HANDLE)s->in_w);
    s->in_w = NULL;
  }
  if (s->out_r) {
    CloseHandle((HANDLE)s->out_r);
    s->out_r = NULL;
  }
  if (s->hpc && g_ClosePseudoConsole) {
    g_ClosePseudoConsole((HPCON)s->hpc);
    s->hpc = NULL;
  }
  if (s->proc) {
    CloseHandle((HANDLE)s->proc);
    s->proc = NULL;
  }
  if (s->job) {
    CloseHandle((HANDLE)s->job);
    s->job = NULL;
  }
}

static void *reader_main(void *arg) {
  pty_sess_t *s = arg;
  char id[PTY_ID_LEN];
  /* memcpy: snprintf("%s") on id[] next to shell[OS_PATH_MAX] trips
   * -Werror=format-truncation (gcc assumes the string may run past id). */
  memcpy(id, s->id, PTY_ID_LEN);
  char buf[PTY_OUT_CHUNK];
  for (;;) {
    DWORD n = 0;
    BOOL ok = ReadFile((HANDLE)s->out_r, buf, sizeof(buf), &n, NULL);
    if (!ok || n == 0)
      break;
    emit_out(id, buf, (size_t)n);
  }
  int code = 1;
  if (s->proc) {
    WaitForSingleObject((HANDLE)s->proc, 2000);
    DWORD ec = 1;
    GetExitCodeProcess((HANDLE)s->proc, &ec);
    code = (int)ec;
  }
  pthread_mutex_lock(&g_mu);
  s->alive = 0;
  sess_close_handles_win(s);
  s->reader_started = 0;
  pthread_mutex_unlock(&g_mu);
  emit_exit(id, code);
  return NULL;
}

static int spawn_conpty(pty_sess_t *s, const char *cwd, char *err,
                        size_t err_sz) {
  if (conpty_load() != 0) {
    if (err && err_sz)
      snprintf(err, err_sz, "ConPTY unavailable (Windows 10 1809+ required)");
    return -1;
  }

  SECURITY_ATTRIBUTES sa;
  memset(&sa, 0, sizeof(sa));
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE hPipePTYIn = NULL, hPipeOut = NULL;
  HANDLE hPipeIn = NULL, hPipePTYOut = NULL;
  if (!CreatePipe(&hPipePTYIn, &hPipeOut, &sa, 0) ||
      !CreatePipe(&hPipeIn, &hPipePTYOut, &sa, 0)) {
    if (err && err_sz)
      snprintf(err, err_sz, "CreatePipe failed");
    if (hPipePTYIn)
      CloseHandle(hPipePTYIn);
    if (hPipeOut)
      CloseHandle(hPipeOut);
    if (hPipeIn)
      CloseHandle(hPipeIn);
    if (hPipePTYOut)
      CloseHandle(hPipePTYOut);
    return -1;
  }

  COORD size;
  size.X = (SHORT)(s->cols > 0 ? s->cols : 80);
  size.Y = (SHORT)(s->rows > 0 ? s->rows : 24);
  HPCON hPC = NULL;
  HRESULT hr =
      g_CreatePseudoConsole(size, hPipePTYIn, hPipePTYOut, 0, &hPC);
  CloseHandle(hPipePTYIn);
  CloseHandle(hPipePTYOut);
  if (FAILED(hr) || !hPC) {
    CloseHandle(hPipeIn);
    CloseHandle(hPipeOut);
    if (err && err_sz)
      snprintf(err, err_sz, "CreatePseudoConsole failed (0x%08lx)",
               (unsigned long)hr);
    return -1;
  }

  SIZE_T attr_sz = 0;
  InitializeProcThreadAttributeList(NULL, 1, 0, &attr_sz);
  LPPROC_THREAD_ATTRIBUTE_LIST attr =
      (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attr_sz);
  if (!attr ||
      !InitializeProcThreadAttributeList(attr, 1, 0, &attr_sz) ||
      !UpdateProcThreadAttribute(attr, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                 hPC, sizeof(hPC), NULL, NULL)) {
    free(attr);
    g_ClosePseudoConsole(hPC);
    CloseHandle(hPipeIn);
    CloseHandle(hPipeOut);
    if (err && err_sz)
      snprintf(err, err_sz, "proc thread attribute failed");
    return -1;
  }

  const char *base = path_base(s->shell);
  char cmdline[OS_PATH_MAX + 32];
  if (is_hermit_embed_shell(base))
    snprintf(cmdline, sizeof(cmdline), "\"%s\" --lazybox-sh", s->shell);
  else if (is_multicall_base(base))
    snprintf(cmdline, sizeof(cmdline), "\"%s\" sh", s->shell);
  else
    snprintf(cmdline, sizeof(cmdline), "\"%s\"", s->shell);

  wchar_t *wcmd = os_utf8_to_wide(cmdline);
  wchar_t *wcwd = cwd && cwd[0] ? os_utf8_to_wide(cwd) : NULL;
  if (!wcmd) {
    DeleteProcThreadAttributeList(attr);
    free(attr);
    g_ClosePseudoConsole(hPC);
    CloseHandle(hPipeIn);
    CloseHandle(hPipeOut);
    free(wcwd);
    if (err && err_sz)
      snprintf(err, err_sz, "utf16 cmdline failed");
    return -1;
  }

  STARTUPINFOEXW si;
  memset(&si, 0, sizeof(si));
  si.StartupInfo.cb = sizeof(si);
  si.lpAttributeList = attr;

  PROCESS_INFORMATION pi;
  memset(&pi, 0, sizeof(pi));
  DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT;
  BOOL ok = CreateProcessW(NULL, wcmd, NULL, NULL, FALSE, flags, NULL, wcwd,
                           &si.StartupInfo, &pi);
  free(wcmd);
  free(wcwd);
  DeleteProcThreadAttributeList(attr);
  free(attr);

  if (!ok) {
    g_ClosePseudoConsole(hPC);
    CloseHandle(hPipeIn);
    CloseHandle(hPipeOut);
    if (err && err_sz)
      snprintf(err, err_sz, "CreateProcess failed (%lu)",
               (unsigned long)GetLastError());
    return -1;
  }

  HANDLE job = CreateJobObjectW(NULL, NULL);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
    memset(&jeli, 0, sizeof(jeli));
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli,
                            sizeof(jeli));
    AssignProcessToJobObject(job, pi.hProcess);
  }
  CloseHandle(pi.hThread);

  s->hpc = hPC;
  s->in_w = hPipeOut;
  s->out_r = hPipeIn;
  s->proc = pi.hProcess;
  s->job = job;
  return 0;
}

#else /* ! _WIN32 */

static void *reader_main(void *arg) {
  pty_sess_t *s = arg;
  char id[PTY_ID_LEN];
  /* memcpy: snprintf("%s") on id[] next to shell[OS_PATH_MAX] trips
   * -Werror=format-truncation (gcc assumes the string may run past id). */
  memcpy(id, s->id, PTY_ID_LEN);
  char buf[PTY_OUT_CHUNK];
  for (;;) {
    ssize_t n = read(s->master, buf, sizeof(buf));
    if (n > 0) {
      emit_out(id, buf, (size_t)n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    break;
  }
  int code = 0;
  if (s->pid > 0) {
    int st = 0;
    while (waitpid(s->pid, &st, 0) < 0 && errno == EINTR)
      ;
    if (WIFEXITED(st))
      code = WEXITSTATUS(st);
    else if (WIFSIGNALED(st))
      code = 128 + WTERMSIG(st);
  }
  pthread_mutex_lock(&g_mu);
  s->alive = 0;
  if (s->master >= 0) {
    close(s->master);
    s->master = -1;
  }
  s->pid = 0;
  s->reader_started = 0;
  pthread_mutex_unlock(&g_mu);
  emit_exit(id, code);
  return NULL;
}

static int spawn_posix(pty_sess_t *s, const char *cwd, char *err,
                       size_t err_sz) {
  int master = posix_openpt(O_RDWR | O_NOCTTY);
  if (master < 0) {
    if (err && err_sz)
      snprintf(err, err_sz, "posix_openpt: %s", strerror(errno));
    return -1;
  }
  if (grantpt(master) != 0 || unlockpt(master) != 0) {
    if (err && err_sz)
      snprintf(err, err_sz, "grant/unlock pt: %s", strerror(errno));
    close(master);
    return -1;
  }
  char *slave_name = ptsname(master);
  if (!slave_name) {
    if (err && err_sz)
      snprintf(err, err_sz, "ptsname failed");
    close(master);
    return -1;
  }
  char slave_path[OS_PATH_MAX];
  snprintf(slave_path, sizeof(slave_path), "%s", slave_name);

  struct winsize ws;
  memset(&ws, 0, sizeof(ws));
  ws.ws_col = (unsigned short)(s->cols > 0 ? s->cols : 80);
  ws.ws_row = (unsigned short)(s->rows > 0 ? s->rows : 24);
  ioctl(master, TIOCSWINSZ, &ws);

#ifdef CST_HAS_LAZYBOX
  int embedded_lazybox =
      strcmp(s->shell, "lazybox") == 0 && pty_embedded_wanted();
#endif
  pid_t pid = fork();
  if (pid < 0) {
    if (err && err_sz)
      snprintf(err, err_sz, "fork: %s", strerror(errno));
    close(master);
    return -1;
  }
  if (pid == 0) {
    /* Child: become session leader, attach slave as controlling tty. */
    close(master);
    if (setsid() < 0)
      _exit(126);
    int slave = open(slave_path, O_RDWR);
    if (slave < 0)
      _exit(126);
#ifdef TIOCSCTTY
    ioctl(slave, TIOCSCTTY, 0);
#endif
    dup2(slave, STDIN_FILENO);
    dup2(slave, STDOUT_FILENO);
    dup2(slave, STDERR_FILENO);
    if (slave > 2)
      close(slave);
    if (cwd && cwd[0] && chdir(cwd) != 0)
      _exit(126);
    setenv("TERM", "xterm-256color", 1);
    setenv("COLORTERM", "truecolor", 0);
#ifdef CST_HAS_LAZYBOX
    if (embedded_lazybox) {
      char *largv[3];
      largv[0] = (char *)"hermit";
      largv[1] = (char *)"--lazybox-sh";
      largv[2] = NULL;
      hermit_lazybox_dispatch(2, largv);
      _exit(127);
    }
#endif
    const char *base = path_base(s->shell);
    char *argv[4];
    int i = 0;
    argv[i++] = s->shell;
    if (is_hermit_embed_shell(base))
      argv[i++] = "--lazybox-sh";
    else if (is_multicall_base(base))
      argv[i++] = "sh";
    argv[i] = NULL;
    execvp(s->shell, argv);
    _exit(127);
  }

  s->master = master;
  s->pid = pid;
  return 0;
}
#endif /* !_WIN32 */

int cst_pty_open(const cst_pty_open_opts_t *opts, char *id_out, size_t id_sz,
                 char *shell_out, size_t shell_sz, char *err, size_t err_sz) {
  if (err && err_sz)
    err[0] = 0;
  char shell[OS_PATH_MAX];
  if (cst_pty_resolve_shell(shell, sizeof(shell)) != 0) {
    if (err && err_sz)
      snprintf(err, err_sz, "cannot resolve PTY shell");
    return -1;
  }

  pthread_mutex_lock(&g_mu);
  pty_sess_t *s = alloc_locked();
  if (!s) {
    pthread_mutex_unlock(&g_mu);
    if (err && err_sz)
      snprintf(err, err_sz, "too many PTY sessions (max %d)", PTY_MAX);
    return -1;
  }
  memset(s, 0, sizeof(*s));
  mint_id_locked(s->id, sizeof(s->id));
  snprintf(s->shell, sizeof(s->shell), "%s", shell);
  s->cols = opts && opts->cols > 0 ? opts->cols : 80;
  s->rows = opts && opts->rows > 0 ? opts->rows : 24;
#ifndef _WIN32
  s->master = -1;
#endif
  const char *cwd = opts && opts->cwd && opts->cwd[0] ? opts->cwd : NULL;
  char local_err[192] = "";
#ifdef _WIN32
  int rc = spawn_conpty(s, cwd, local_err, sizeof(local_err));
#else
  int rc = spawn_posix(s, cwd, local_err, sizeof(local_err));
#endif
  if (rc != 0) {
    memset(s, 0, sizeof(*s));
#ifndef _WIN32
    s->master = -1;
#endif
    pthread_mutex_unlock(&g_mu);
    if (err && err_sz)
      snprintf(err, err_sz, "%s", local_err[0] ? local_err : "PTY spawn failed");
    return -1;
  }
  s->alive = 1;
  s->reader_started = 1;
  if (pthread_create(&s->reader, NULL, reader_main, s) != 0) {
#ifdef _WIN32
    sess_kill_win(s);
    sess_close_handles_win(s);
#else
    kill(s->pid, SIGKILL);
    close(s->master);
    waitpid(s->pid, NULL, 0);
#endif
    memset(s, 0, sizeof(*s));
#ifndef _WIN32
    s->master = -1;
#endif
    pthread_mutex_unlock(&g_mu);
    if (err && err_sz)
      snprintf(err, err_sz, "PTY reader thread failed");
    return -1;
  }
  char id_copy[PTY_ID_LEN];
  memcpy(id_copy, s->id, PTY_ID_LEN);
  char shell_copy[OS_PATH_MAX];
  memcpy(shell_copy, s->shell, OS_PATH_MAX);
  pthread_mutex_unlock(&g_mu);

  if (id_out && id_sz)
    snprintf(id_out, id_sz, "%s", id_copy);
  if (shell_out && shell_sz)
    snprintf(shell_out, shell_sz, "%s", shell_copy);
  return 0;
}

int cst_pty_write(const char *id, const char *data, size_t n) {
  if (!data && n)
    return -1;
  pthread_mutex_lock(&g_mu);
  pty_sess_t *s = find_locked(id);
  if (!s) {
    pthread_mutex_unlock(&g_mu);
    return -1;
  }
#ifdef _WIN32
  HANDLE h = (HANDLE)s->in_w;
  pthread_mutex_unlock(&g_mu);
  if (!h)
    return -1;
  size_t off = 0;
  while (off < n) {
    DWORD wrote = 0;
    DWORD chunk = (DWORD)((n - off) > 16384 ? 16384 : (n - off));
    if (!WriteFile(h, data + off, chunk, &wrote, NULL) || wrote == 0)
      return -1;
    off += (size_t)wrote;
  }
  return 0;
#else
  int fd = s->master;
  pthread_mutex_unlock(&g_mu);
  if (fd < 0)
    return -1;
  size_t off = 0;
  while (off < n) {
    ssize_t w = write(fd, data + off, n - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    off += (size_t)w;
  }
  return 0;
#endif
}

int cst_pty_resize(const char *id, int cols, int rows) {
  if (cols < 1 || rows < 1 || cols > 1000 || rows > 1000)
    return -1;
  pthread_mutex_lock(&g_mu);
  pty_sess_t *s = find_locked(id);
  if (!s) {
    pthread_mutex_unlock(&g_mu);
    return -1;
  }
  s->cols = cols;
  s->rows = rows;
#ifdef _WIN32
  HPCON hpc = (HPCON)s->hpc;
  pthread_mutex_unlock(&g_mu);
  if (!hpc || !g_ResizePseudoConsole)
    return -1;
  COORD size;
  size.X = (SHORT)cols;
  size.Y = (SHORT)rows;
  return SUCCEEDED(g_ResizePseudoConsole(hpc, size)) ? 0 : -1;
#else
  int fd = s->master;
  pthread_mutex_unlock(&g_mu);
  if (fd < 0)
    return -1;
  struct winsize ws;
  memset(&ws, 0, sizeof(ws));
  ws.ws_col = (unsigned short)cols;
  ws.ws_row = (unsigned short)rows;
  return ioctl(fd, TIOCSWINSZ, &ws) == 0 ? 0 : -1;
#endif
}

int cst_pty_close(const char *id) {
  pthread_mutex_lock(&g_mu);
  pty_sess_t *s = find_locked(id);
  if (!s) {
    pthread_mutex_unlock(&g_mu);
    return -1;
  }
  s->alive = 0;
  pthread_t th = s->reader;
  int joined = s->reader_started;
#ifdef _WIN32
  sess_kill_win(s);
  /* Closing the pipes wakes the reader. */
  if (s->in_w) {
    CloseHandle((HANDLE)s->in_w);
    s->in_w = NULL;
  }
  if (s->out_r) {
    CloseHandle((HANDLE)s->out_r);
    s->out_r = NULL;
  }
#else
  if (s->pid > 0)
    kill(s->pid, SIGHUP);
  if (s->master >= 0) {
    close(s->master);
    s->master = -1;
  }
#endif
  pthread_mutex_unlock(&g_mu);
  if (joined)
    pthread_join(th, NULL);
  return 0;
}

int cst_pty_alive(const char *id) {
  pthread_mutex_lock(&g_mu);
  pty_sess_t *s = find_locked(id);
  int alive = s != NULL;
  pthread_mutex_unlock(&g_mu);
  return alive;
}

int cst_pty_count(void) {
  pthread_mutex_lock(&g_mu);
  int n = 0;
  for (int i = 0; i < PTY_MAX; i++)
    if (g_sess[i].alive)
      n++;
  pthread_mutex_unlock(&g_mu);
  return n;
}

void cst_pty_close_all(void) {
  char ids[PTY_MAX][PTY_ID_LEN];
  int n = 0;
  pthread_mutex_lock(&g_mu);
  for (int i = 0; i < PTY_MAX; i++) {
    if (g_sess[i].alive || g_sess[i].reader_started) {
      memcpy(ids[n], g_sess[i].id, PTY_ID_LEN);
      n++;
    }
  }
  pthread_mutex_unlock(&g_mu);
  for (int i = 0; i < n; i++)
    cst_pty_close(ids[i]);
}
