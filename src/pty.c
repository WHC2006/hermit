/* Interactive PTY: Hermit owns the master; the embedded lazybox `sh` is
 * spawned on the slave. Output is coalesced (≈20 ms / 16 KB), byte-offset
 * addressed and kept in a 256 KB replay ring for attach/reattach. */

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
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#endif

static void pty_sleep_ms(int ms) {
#ifdef _WIN32
  Sleep((DWORD)ms);
#else
  usleep((useconds_t)(ms * 1000));
#endif
}

#define PTY_MAX 8
#define PTY_ID_LEN 16
#define PTY_OUT_CHUNK 16384
#define PTY_REPLAY_CAP (256 * 1024)
#define PTY_COALESCE_MS 20
#define PTY_EXITED_TTL_MS (300 * 1000)
#define PTY_ALIVE_IDLE_DEFAULT_MS (2 * 3600 * 1000)

typedef struct pty_sess {
  int used;
  char id[PTY_ID_LEN];
  char shell[CST_PTY_SHELL_MAX];
  char cwd[CST_PTY_CWD_MAX];
  char interpreter[16];
  int embedded;
  int alive, exited, closing;
  int exit_code;
  int cols, rows;
  unsigned long long created_wall_ms, last_active_ms, exited_wall_ms;
  pthread_t reader;
  int reader_started, reader_joinable;
  /* Replay ring: bytes [ring_start, total_bytes) with the retained tail. */
  char *replay;
  size_t replay_len;
  unsigned long long ring_start, total_bytes;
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

static void sess_reset_locked(pty_sess_t *s) {
  memset(s, 0, sizeof(*s));
#ifndef _WIN32
  s->master = -1;
#endif
}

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

static const char *path_base(const char *p) {
  const char *s = strrchr(p, '/');
#ifdef _WIN32
  const char *s2 = strrchr(p, '\\');
  if (s2 && (!s || s2 > s))
    s = s2;
#endif
  return s ? s + 1 : p;
}

#ifndef CST_HAS_LAZYBOX
static int file_exists_x(const char *p) {
#ifdef _WIN32
  DWORD a = GetFileAttributesA(p);
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
  return access(p, X_OK) == 0;
#endif
}
#endif

static int is_multicall_base(const char *base) {
  return base && (strncmp(base, "lazybox", 7) == 0 ||
                  strncmp(base, "busybox", 7) == 0);
}

static int is_hermit_embed_shell(const char *base) {
  return base && (strncmp(base, "hermit", 6) == 0 ||
                  strncmp(base, "cst-agent", 9) == 0);
}

int cst_pty_resolve_shell_ex(char *out, size_t out_sz, int *embedded,
                             char *interpreter, size_t interpreter_sz,
                             char *err, size_t err_sz) {
  if (err && err_sz)
    err[0] = 0;
  if (interpreter && interpreter_sz)
    interpreter[0] = 0;
  if (embedded)
    *embedded = 0;
  if (!out || out_sz < 2)
    return -1;
  const char *env = hermit_getenv("PTY_SHELL");
  if (env && env[0]) {
    snprintf(out, out_sz, "%s", env);
    if (interpreter)
      snprintf(interpreter, interpreter_sz, "shell");
    return 0;
  }
#ifdef CST_HAS_LAZYBOX
#if defined(__ANDROID__)
  int want_embed = 1;
#else
  int want_embed = strcmp(hermit_getenv("PTY_EMBED"), "1") == 0;
#endif
  if (want_embed) {
    /* Android APK cannot re-exec itself; dispatch lazybox in-process. */
    snprintf(out, out_sz, "%s", "lazybox");
    if (embedded)
      *embedded = 1;
    if (interpreter)
      snprintf(interpreter, interpreter_sz, "%s", "lazybox");
    return 0;
  }
  /* Desktop single-file: always the embedded lazybox via self --lazybox-sh,
   * regardless of the executable's basename. */
  if (os_exe_path(out, out_sz) != 0 || !out[0]) {
    if (err && err_sz)
      snprintf(err, err_sz,
               "cannot locate the hermit executable for embedded lazybox shell");
    return -1;
  }
  if (interpreter)
    snprintf(interpreter, interpreter_sz, "%s", "lazybox");
  return 0;
#else
  /* Builds without the embedded lazybox (dev/CI builds) still need a working
   * terminal: prefer a bundled/PATH lazybox, then the user's login shell. */
  (void)is_multicall_base;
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
        if (interpreter)
          snprintf(interpreter, interpreter_sz, "lazybox");
        return 0;
      }
    }
  }
#ifdef _WIN32
  if (file_exists_x("lazybox.exe")) {
    snprintf(out, out_sz, "lazybox.exe");
    if (interpreter)
      snprintf(interpreter, interpreter_sz, "lazybox");
    return 0;
  }
#else
  {
    const char *path = getenv("PATH");
    if (path && path[0]) {
      char chunk[OS_PATH_MAX];
      const char *q = path;
      while (*q) {
        const char *colon = strchr(q, ':');
        size_t n = colon ? (size_t)(colon - q) : strlen(q);
        if (n > 0 && n < sizeof(chunk)) {
          memcpy(chunk, q, n);
          chunk[n] = 0;
          char cand[OS_PATH_MAX];
          if (os_path_join(cand, sizeof(cand), chunk, "lazybox") == 0 &&
              file_exists_x(cand)) {
            snprintf(out, out_sz, "%s", cand);
            if (interpreter)
              snprintf(interpreter, interpreter_sz, "lazybox");
            return 0;
          }
        }
        if (!colon)
          break;
        q = colon + 1;
      }
    }
  }
#endif
  if (os_resolve_shell(out, out_sz) == 0) {
    if (interpreter)
      snprintf(interpreter, interpreter_sz, "shell");
    return 0;
  }
  if (err && err_sz)
    snprintf(err, err_sz,
             "no shell available for interactive PTY; set HERMIT_PTY_SHELL");
  return -1;
#endif
}

int cst_pty_resolve_shell(char *out, size_t out_sz) {
  return cst_pty_resolve_shell_ex(out, out_sz, NULL, NULL, 0, NULL, 0);
}

static void emit_out(const char *id, const char *data, size_t n,
                     unsigned long long offset) {
  cst_pty_hooks_t h;
  pthread_mutex_lock(&g_mu);
  h = g_hooks;
  pthread_mutex_unlock(&g_mu);
  if (h.on_out && n)
    h.on_out(id, data, n, offset, h.userdata);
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
  for (int i = 0; i < PTY_MAX; i++)
    if (g_sess[i].used && strcmp(g_sess[i].id, id) == 0)
      return &g_sess[i];
  return NULL;
}

static pty_sess_t *alloc_locked(void) {
  for (int i = 0; i < PTY_MAX; i++) {
    if (!g_sess[i].used && !g_sess[i].reader_started) {
      pty_sess_t *s = &g_sess[i];
      sess_reset_locked(s);
      return s;
    }
  }
  return NULL;
}

static void mint_id_locked(char *id, size_t n) {
  snprintf(id, n, "p%u", ++g_next_id);
}

static void fill_info(const pty_sess_t *s, cst_pty_info_t *out) {
  if (!out)
    return;
  memset(out, 0, sizeof(*out));
  snprintf(out->id, sizeof(out->id), "%s", s->id);
  snprintf(out->shell, sizeof(out->shell), "%s", s->shell);
  snprintf(out->cwd, sizeof(out->cwd), "%s", s->cwd);
  snprintf(out->interpreter, sizeof(out->interpreter), "%s", s->interpreter);
  out->embedded = s->embedded;
  out->cols = s->cols;
  out->rows = s->rows;
  out->alive = s->alive;
  out->exited = s->exited;
  out->exit_code = s->exit_code;
  out->created_wall_ms = s->created_wall_ms;
  out->last_active_ms = s->last_active_ms;
  out->exited_wall_ms = s->exited_wall_ms;
  out->total_bytes = s->total_bytes;
}

/* Append to the replay ring and return this chunk's starting byte offset.
 * Called with g_mu held. */
/* Out-of-line so the compiler does not try to prove the tail slice fits the
 * caller's fixed read buffer when a large caller arrives. */
static __attribute__((noinline)) void replay_tail_copy(char *dst,
                                                       const char *data,
                                                       size_t n) {
  if (n > PTY_REPLAY_CAP) {
    data += n - PTY_REPLAY_CAP;
    n = PTY_REPLAY_CAP;
  }
  memcpy(dst, data, n);
}

static unsigned long long record_output_locked(pty_sess_t *s, const char *data,
                                               size_t n) {
  unsigned long long offset = s->total_bytes;
  s->total_bytes += n;
  if (s->replay) {
    if (n >= PTY_REPLAY_CAP) {
      replay_tail_copy(s->replay, data, n);
      s->replay_len = PTY_REPLAY_CAP;
      s->ring_start = s->total_bytes - PTY_REPLAY_CAP;
    } else {
      if (s->replay_len + n > PTY_REPLAY_CAP) {
        size_t drop = s->replay_len + n - PTY_REPLAY_CAP;
        memmove(s->replay, s->replay + drop, s->replay_len - drop);
        s->replay_len -= drop;
        s->ring_start += drop;
      }
      memcpy(s->replay + s->replay_len, data, n);
      s->replay_len += n;
    }
  }
  s->last_active_ms = (unsigned long long)os_wall_ms();
  return offset;
}

static void cleanup_expired(void) {
  char ids[PTY_MAX][PTY_ID_LEN];
  int n = 0;
  unsigned long long ttl = PTY_EXITED_TTL_MS;
  const char *e = hermit_getenv("PTY_IDLE_MS");
  unsigned long long alive_idle =
      e && e[0] && atoll(e) > 0
          ? (unsigned long long)atoll(e)
          : (unsigned long long)PTY_ALIVE_IDLE_DEFAULT_MS;
  unsigned long long now = (unsigned long long)os_wall_ms();
  pthread_mutex_lock(&g_mu);
  for (int i = 0; i < PTY_MAX; i++) {
    pty_sess_t *s = &g_sess[i];
    if (!s->used || s->closing || s->reader_started)
      continue;
    if ((s->exited && s->exited_wall_ms > 0 &&
         now - s->exited_wall_ms > ttl) ||
        (s->alive && s->last_active_ms > 0 &&
         now - s->last_active_ms > alive_idle)) {
      if (n < PTY_MAX)
        memcpy(ids[n++], s->id, PTY_ID_LEN);
    }
  }
  pthread_mutex_unlock(&g_mu);
  for (int i = 0; i < n; i++)
    cst_pty_close(ids[i]);
}

static int reap_one_exited(void) {
  char id[PTY_ID_LEN] = "";
  unsigned long long oldest = 0;
  pthread_mutex_lock(&g_mu);
  for (int i = 0; i < PTY_MAX; i++) {
    pty_sess_t *s = &g_sess[i];
    if (!s->used || s->alive || s->reader_started || s->closing)
      continue;
    if (!id[0] || s->exited_wall_ms < oldest) {
      oldest = s->exited_wall_ms;
      memcpy(id, s->id, PTY_ID_LEN);
    }
  }
  pthread_mutex_unlock(&g_mu);
  if (!id[0])
    return -1;
  cst_pty_close(id);
  return 0;
}

#ifdef _WIN32
static void sess_kill_win(pty_sess_t *s) {
  if (s->proc)
    TerminateProcess((HANDLE)s->proc, 1);
  if (s->job)
    TerminateJobObject((HANDLE)s->job, 1);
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
  memcpy(id, s->id, PTY_ID_LEN);
  char buf[PTY_OUT_CHUNK];
  for (;;) {
    DWORD n = 0;
    BOOL ok = ReadFile((HANDLE)s->out_r, buf, sizeof(buf), &n, NULL);
    if (!ok || n == 0)
      break;
    unsigned long long off = 0;
    pthread_mutex_lock(&g_mu);
    off = record_output_locked(s, buf, (size_t)n);
    pthread_mutex_unlock(&g_mu);
    emit_out(id, buf, (size_t)n, off);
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
  s->exited = 1;
  s->exit_code = code;
  s->exited_wall_ms = (unsigned long long)os_wall_ms();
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
  HRESULT hr = g_CreatePseudoConsole(size, hPipePTYIn, hPipePTYOut, 0, &hPC);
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
  char cmdline[CST_PTY_SHELL_MAX + 32];
  if (s->embedded)
    snprintf(cmdline, sizeof(cmdline), "\"%s\" --lazybox-sh", s->shell);
  else if (is_hermit_embed_shell(base) || !strcmp(s->interpreter, "lazybox"))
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
  memcpy(id, s->id, PTY_ID_LEN);
  int fd = s->master;
  char buf[PTY_OUT_CHUNK];
  for (;;) {
    struct pollfd pfd = {fd, POLLIN, 0};
    int pr = poll(&pfd, 1, 50);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (pr == 0)
      continue;
    if (!(pfd.revents & (POLLIN | POLLHUP))) {
      if (pfd.revents & (POLLERR | POLLNVAL))
        break;
      continue;
    }
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n > 0) {
      size_t len = (size_t)n;
      /* Coalesce bursts for ~20 ms or 16 KB, whichever comes first. */
      double t0 = os_now_ms();
      while (len < sizeof(buf)) {
        int remain = PTY_COALESCE_MS - (int)(os_now_ms() - t0);
        if (remain <= 0)
          break;
        struct pollfd p2 = {fd, POLLIN, 0};
        int r2 = poll(&p2, 1, remain);
        if (r2 <= 0)
          break;
        ssize_t n2 = read(fd, buf + len, sizeof(buf) - len);
        if (n2 <= 0)
          break;
        len += (size_t)n2;
      }
      unsigned long long off = 0;
      pthread_mutex_lock(&g_mu);
      off = record_output_locked(s, buf, len);
      pthread_mutex_unlock(&g_mu);
      emit_out(id, buf, len, off);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
      continue;
    break;
  }
  int code = 0;
  pid_t pid = 0;
  pthread_mutex_lock(&g_mu);
  pid = s->pid;
  pthread_mutex_unlock(&g_mu);
  if (pid > 0) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
      ;
    if (WIFEXITED(st))
      code = WEXITSTATUS(st);
    else if (WIFSIGNALED(st))
      code = 128 + WTERMSIG(st);
  }
  pthread_mutex_lock(&g_mu);
  s->alive = 0;
  s->exited = 1;
  s->exit_code = code;
  s->exited_wall_ms = (unsigned long long)os_wall_ms();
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

#ifdef __linux__
static pid_t pty_session_of(pid_t pid) {
  char path[64], buf[512];
  snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
  FILE *f = fopen(path, "r");
  if (!f)
    return -1;
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = 0;
  char *rp = strrchr(buf, ')');
  if (!rp)
    return -1;
  char state = 0;
  int ppid = 0, pgrp = 0, sess = 0;
  if (sscanf(rp + 1, " %c %d %d %d", &state, &ppid, &pgrp, &sess) != 4)
    return -1;
  (void)state;
  (void)ppid;
  (void)pgrp;
  return (pid_t)sess;
}
#endif

/* Signal the whole shell session, not just its process group: interactive
 * shells with job control put `cmd &` into separate process groups, so
 * kill(-pid) leaves background children holding the slave open and the
 * reader never sees EOF. Descendants inherit the session id set by setsid(). */
static void pty_kill_session(pid_t pid, int sig) {
  if (pid <= 0)
    return;
  kill(-pid, sig);
  kill(pid, sig);
#ifdef __linux__
  DIR *d = opendir("/proc");
  if (!d)
    return;
  struct dirent *e;
  pid_t self = getpid();
  while ((e = readdir(d)) != NULL) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9')
      continue;
    pid_t p = (pid_t)atoi(e->d_name);
    if (p <= 0 || p == self || p == pid)
      continue;
    if (pty_session_of(p) == pid)
      kill(p, sig);
  }
  closedir(d);
#endif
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

  /* Prepare argv and the environment before fork; only async-signal-safe
   * calls in the child (setenv after fork can deadlock against another
   * thread holding the malloc lock). */
  const char *base = path_base(s->shell);
  char *argv[4];
  int ai = 0;
  argv[ai++] = s->shell;
  if (!s->embedded) {
    if (is_hermit_embed_shell(base) || !strcmp(s->interpreter, "lazybox"))
      argv[ai++] = (char *)"--lazybox-sh";
    else if (is_multicall_base(base))
      argv[ai++] = (char *)"sh";
  }
  argv[ai] = NULL;

  extern char **environ;
  size_t envc = 0;
  while (environ && environ[envc])
    envc++;
  static const char *const fixed_env[] = {
      "TERM=xterm-256color",
      "COLORTERM=truecolor",
      "LANG=C.UTF-8",
      "PS1=\\w$ ",
  };
  char **envp = calloc(envc + 6, sizeof(char *));
  char **owned = calloc(envc + 6, sizeof(char *));
  size_t ec = 0, ownc = 0;
  if (!envp || !owned) {
    free(envp);
    free(owned);
    close(master);
    if (err && err_sz)
      snprintf(err, err_sz, "out of memory preparing environment");
    return -1;
  }
  for (size_t i = 0; i < envc; i++) {
    const char *kv = environ[i];
    const char *eq = strchr(kv, '=');
    size_t klen = eq ? (size_t)(eq - kv) : strlen(kv);
    int overridden = 0;
    for (size_t k = 0; k < sizeof(fixed_env) / sizeof(fixed_env[0]); k++) {
      const char *eq2 = strchr(fixed_env[k], '=');
      size_t k2 = eq2 ? (size_t)(eq2 - fixed_env[k]) : strlen(fixed_env[k]);
      if (k2 == klen && !strncmp(kv, fixed_env[k], klen)) {
        if (k == 2 && strcmp(kv, "LANG=") >= 0) {
          /* Keep an existing locale (e.g. user LANG/LC_*); fallback only when
           * LANG is absent or empty. */
          if (eq && eq[1]) {
            overridden = 0;
            break;
          }
        }
        if (k == 3 && eq && eq[1]) {
          overridden = 0;
          break;
        }
        overridden = 1;
        break;
      }
    }
    if (overridden)
      continue;
    char *dup = strdup(kv);
    if (!dup)
      continue;
    envp[ec++] = dup;
    owned[ownc++] = dup;
  }
  for (size_t k = 0; k < sizeof(fixed_env) / sizeof(fixed_env[0]); k++) {
    const char *eq = strchr(fixed_env[k], '=');
    size_t klen = eq ? (size_t)(eq - fixed_env[k]) : strlen(fixed_env[k]);
    int present = 0;
    for (size_t i = 0; i < ec; i++) {
      if (!strncmp(envp[i], fixed_env[k], klen) && envp[i][klen] == '=') {
        present = 1;
        break;
      }
    }
    if (present && (k == 2 || k == 3))
      continue;
    if (present)
      continue;
    char *dup = strdup(fixed_env[k]);
    if (!dup)
      continue;
    envp[ec++] = dup;
    owned[ownc++] = dup;
  }
  envp[ec] = NULL;

  pid_t pid = fork();
  if (pid < 0) {
    if (err && err_sz)
      snprintf(err, err_sz, "fork: %s", strerror(errno));
    for (size_t i = 0; i < ownc; i++)
      free(owned[i]);
    free(owned);
    free(envp);
    close(master);
    return -1;
  }
  if (pid == 0) {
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
    environ = envp;
#ifdef CST_HAS_LAZYBOX
    if (s->embedded) {
      char *largv[3];
      largv[0] = (char *)"hermit";
      largv[1] = (char *)"--lazybox-sh";
      largv[2] = NULL;
      hermit_lazybox_dispatch(2, largv);
      _exit(127);
    }
#endif
    execvp(s->shell, argv);
    _exit(127);
  }
  for (size_t i = 0; i < ownc; i++)
    free(owned[i]);
  free(owned);
  free(envp);
  /* The child calls setsid(), which already makes it a session and process
   * group leader; calling setpgid(pid, pid) here races with setsid() and can
   * make the child's setsid() fail with EPERM. */
  s->master = master;
  s->pid = pid;
  return 0;
}
#endif /* !_WIN32 */

int cst_pty_open(const cst_pty_open_opts_t *opts, char *id_out, size_t id_sz,
                 char *shell_out, size_t shell_sz, char *err, size_t err_sz) {
  if (err && err_sz)
    err[0] = 0;
  char shell[CST_PTY_SHELL_MAX], interpreter[16] = "";
  int embedded = 0;
  if (cst_pty_resolve_shell_ex(shell, sizeof(shell), &embedded, interpreter,
                               sizeof(interpreter), err, err_sz) != 0)
    return -1;

  cleanup_expired();
  for (int tries = 0; tries < PTY_MAX; tries++) {
    pthread_mutex_lock(&g_mu);
    int full = 1;
    for (int i = 0; i < PTY_MAX; i++)
      if (!g_sess[i].used) {
        full = 0;
        break;
      }
    pthread_mutex_unlock(&g_mu);
    if (!full)
      break;
    if (reap_one_exited() != 0)
      break;
  }

  pthread_mutex_lock(&g_mu);
  pty_sess_t *s = alloc_locked();
  if (!s) {
    pthread_mutex_unlock(&g_mu);
    if (err && err_sz)
      snprintf(err, err_sz, "too many PTY sessions (max %d)", PTY_MAX);
    return -1;
  }
  mint_id_locked(s->id, sizeof(s->id));
  s->used = 1;
  snprintf(s->shell, sizeof(s->shell), "%s", shell);
  snprintf(s->interpreter, sizeof(s->interpreter), "%s",
           interpreter[0] ? interpreter : "shell");
  s->embedded = embedded;
  s->cols = opts && opts->cols > 0 ? opts->cols : 80;
  s->rows = opts && opts->rows > 0 ? opts->rows : 24;
#ifndef _WIN32
  s->master = -1;
#endif
  const char *cwd = opts && opts->cwd && opts->cwd[0] ? opts->cwd : NULL;
  if (cwd)
    snprintf(s->cwd, sizeof(s->cwd), "%s", cwd);
  s->created_wall_ms = (unsigned long long)os_wall_ms();
  s->last_active_ms = s->created_wall_ms;
  s->replay = malloc(PTY_REPLAY_CAP);
  if (!s->replay) {
    sess_reset_locked(s);
    pthread_mutex_unlock(&g_mu);
    if (err && err_sz)
      snprintf(err, err_sz, "out of memory");
    return -1;
  }
  char local_err[192] = "";
#ifdef _WIN32
  int rc = spawn_conpty(s, cwd, local_err, sizeof(local_err));
#else
  int rc = spawn_posix(s, cwd, local_err, sizeof(local_err));
#endif
  if (rc != 0) {
    free(s->replay);
    sess_reset_locked(s);
    pthread_mutex_unlock(&g_mu);
    if (err && err_sz)
      snprintf(err, err_sz, "%s", local_err[0] ? local_err : "PTY spawn failed");
    return -1;
  }
  s->alive = 1;
  s->reader_started = 1;
  s->reader_joinable = 1;
  if (pthread_create(&s->reader, NULL, reader_main, s) != 0) {
#ifdef _WIN32
    sess_kill_win(s);
    sess_close_handles_win(s);
#else
    if (s->pid > 0)
      kill(-s->pid, SIGKILL);
    if (s->master >= 0)
      close(s->master);
    if (s->pid > 0)
      waitpid(s->pid, NULL, 0);
#endif
    free(s->replay);
    sess_reset_locked(s);
    pthread_mutex_unlock(&g_mu);
    if (err && err_sz)
      snprintf(err, err_sz, "PTY reader thread failed");
    return -1;
  }
  char id_copy[PTY_ID_LEN];
  memcpy(id_copy, s->id, PTY_ID_LEN);
  char shell_copy[CST_PTY_SHELL_MAX];
  memcpy(shell_copy, s->shell, CST_PTY_SHELL_MAX);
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
  if (!s || !s->alive) {
    pthread_mutex_unlock(&g_mu);
    return -1;
  }
  s->last_active_ms = (unsigned long long)os_wall_ms();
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
  if (!s || !s->alive) {
    pthread_mutex_unlock(&g_mu);
    return -1;
  }
  s->cols = cols;
  s->rows = rows;
  s->last_active_ms = (unsigned long long)os_wall_ms();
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
  if (s->closing) {
    pthread_mutex_unlock(&g_mu);
    return 0;
  }
  s->closing = 1;
  int started = s->reader_started;
  int alive = s->alive;
#ifndef _WIN32
  pid_t pid = s->pid;
#else
  if (alive)
    sess_kill_win(s);
  if (s->in_w) {
    CloseHandle((HANDLE)s->in_w);
    s->in_w = NULL;
  }
  if (s->out_r) {
    CloseHandle((HANDLE)s->out_r);
    s->out_r = NULL;
  }
#endif
  pthread_mutex_unlock(&g_mu);
#ifndef _WIN32
  if (alive && pid > 0)
    pty_kill_session(pid, SIGHUP);
  /* Interruptible wait: reader polls with a short timeout, so shutdown never
   * wedges on close/read/pthread_join. Escalate SIGHUP → SIGKILL. */
  for (int waited = 0; started && waited < 1500; waited += 20) {
    pty_sleep_ms(20);
    pthread_mutex_lock(&g_mu);
    s = find_locked(id);
    started = s ? s->reader_started : 0;
    alive = s ? s->alive : 0;
    pid = s ? s->pid : 0;
    pthread_mutex_unlock(&g_mu);
    if (!started)
      break;
    if (waited == 500 && alive && pid > 0)
      pty_kill_session(pid, SIGKILL);
  }
  if (started) {
    pthread_mutex_lock(&g_mu);
    s = find_locked(id);
    alive = s ? s->alive : 0;
    pid = s ? s->pid : 0;
    pthread_mutex_unlock(&g_mu);
    if (alive && pid > 0)
      pty_kill_session(pid, SIGKILL);
    for (int waited = 0; started && waited < 2500; waited += 20) {
      pty_sleep_ms(20);
      pthread_mutex_lock(&g_mu);
      s = find_locked(id);
      started = s ? s->reader_started : 0;
      pthread_mutex_unlock(&g_mu);
    }
  }
  if (started) {
    /* Last resort: do not join a thread that refuses to stop; leave the slot
     * marked closing so it is never reused under a live reader. */
    return 0;
  }
#else
  for (int waited = 0; started && waited < 3000; waited += 20) {
    pty_sleep_ms(20);
    pthread_mutex_lock(&g_mu);
    s = find_locked(id);
    started = s ? s->reader_started : 0;
    pthread_mutex_unlock(&g_mu);
  }
  if (started)
    return 0;
#endif
  pthread_t th;
  int do_join = 0;
  pthread_mutex_lock(&g_mu);
  s = find_locked(id);
  if (!s) {
    pthread_mutex_unlock(&g_mu);
    return 0;
  }
  th = s->reader;
  do_join = s->reader_joinable;
  s->reader_joinable = 0;
  if (!do_join) {
    free(s->replay);
    sess_reset_locked(s);
    pthread_mutex_unlock(&g_mu);
    return 0;
  }
  pthread_mutex_unlock(&g_mu);
  pthread_join(th, NULL);
  pthread_mutex_lock(&g_mu);
  s = find_locked(id);
  if (s) {
    free(s->replay);
    sess_reset_locked(s);
  }
  pthread_mutex_unlock(&g_mu);
  return 0;
}

int cst_pty_alive(const char *id) {
  pthread_mutex_lock(&g_mu);
  pty_sess_t *s = find_locked(id);
  int alive = s && s->alive;
  pthread_mutex_unlock(&g_mu);
  return alive;
}

int cst_pty_count(void) {
  pthread_mutex_lock(&g_mu);
  int n = 0;
  for (int i = 0; i < PTY_MAX; i++)
    if (g_sess[i].used)
      n++;
  pthread_mutex_unlock(&g_mu);
  return n;
}

void cst_pty_close_all(void) {
  char ids[PTY_MAX][PTY_ID_LEN];
  int n = 0;
  pthread_mutex_lock(&g_mu);
  for (int i = 0; i < PTY_MAX; i++) {
    if (g_sess[i].used) {
      memcpy(ids[n], g_sess[i].id, PTY_ID_LEN);
      n++;
    }
  }
  pthread_mutex_unlock(&g_mu);
  for (int i = 0; i < n; i++)
    cst_pty_close(ids[i]);
}

int cst_pty_info(const char *id, cst_pty_info_t *out) {
  if (!id || !out)
    return -1;
  cleanup_expired();
  pthread_mutex_lock(&g_mu);
  pty_sess_t *s = find_locked(id);
  if (!s) {
    pthread_mutex_unlock(&g_mu);
    return -1;
  }
  fill_info(s, out);
  pthread_mutex_unlock(&g_mu);
  return 0;
}

int cst_pty_list(cst_pty_info_t *out, int max) {
  if (!out || max <= 0)
    return 0;
  cleanup_expired();
  int n = 0;
  pthread_mutex_lock(&g_mu);
  for (int i = 0; i < PTY_MAX && n < max; i++) {
    if (!g_sess[i].used)
      continue;
    fill_info(&g_sess[i], &out[n]);
    n++;
  }
  pthread_mutex_unlock(&g_mu);
  return n;
}

int cst_pty_attach(const char *id, long long offset, int has_offset,
                   char **replay, size_t *replay_len,
                   unsigned long long *replay_offset,
                   unsigned long long *next_offset, int *reset,
                   cst_pty_info_t *info) {
  if (!id || !replay || !replay_len)
    return -1;
  cleanup_expired();
  pthread_mutex_lock(&g_mu);
  pty_sess_t *s = find_locked(id);
  if (!s) {
    pthread_mutex_unlock(&g_mu);
    return -1;
  }
  unsigned long long start;
  int rst = 0;
  if (!has_offset || offset < 0 ||
      (unsigned long long)offset < s->ring_start ||
      (unsigned long long)offset > s->total_bytes) {
    start = s->ring_start;
    rst = 1;
  } else {
    start = (unsigned long long)offset;
  }
  size_t idx = (size_t)(start - s->ring_start);
  if (idx > s->replay_len)
    idx = s->replay_len;
  size_t n = s->replay_len - idx;
  char *buf = malloc(n + 1);
  if (!buf) {
    pthread_mutex_unlock(&g_mu);
    return -1;
  }
  if (n && s->replay)
    memcpy(buf, s->replay + idx, n);
  buf[n] = 0;
  *replay = buf;
  *replay_len = n;
  if (replay_offset)
    *replay_offset = start;
  if (next_offset)
    *next_offset = s->total_bytes;
  if (reset)
    *reset = rst;
  if (info)
    fill_info(s, info);
  s->last_active_ms = (unsigned long long)os_wall_ms();
  pthread_mutex_unlock(&g_mu);
  return 0;
}
