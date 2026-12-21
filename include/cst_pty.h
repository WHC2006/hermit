#ifndef CST_PTY_H
#define CST_PTY_H

/* Interactive PTY sessions for the WebView terminal.
 *
 * Hermit owns the PTY master (posix_openpt / Android /dev/ptmx, or Windows
 * ConPTY). The slave runs the embedded lazybox `sh` (`hermit --lazybox-sh` on
 * desktop, in-process dispatch on Android/PTY_EMBED=1). Sessions survive a
 * detached UI: output is coalesced, byte-offset addressed and kept in a
 * bounded replay ring so a reconnecting terminal can catch up. */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CST_PTY_SHELL_MAX 512
#define CST_PTY_CWD_MAX 1024

typedef struct {
  char id[16];
  char shell[CST_PTY_SHELL_MAX];
  char cwd[CST_PTY_CWD_MAX];
  char interpreter[16]; /* "lazybox" or "shell" */
  int embedded;         /* 1 = in-process lazybox dispatch */
  int cols, rows;
  int alive;
  int exited;
  int exit_code;
  unsigned long long created_wall_ms;
  unsigned long long last_active_ms;
  unsigned long long exited_wall_ms;
  unsigned long long total_bytes;
} cst_pty_info_t;

/* offset = byte offset of the first byte of data in this session's stream. */
typedef void (*cst_pty_out_fn)(const char *id, const char *data, size_t n,
                               unsigned long long offset, void *ud);
typedef void (*cst_pty_exit_fn)(const char *id, int exit_code, void *ud);

typedef struct {
  cst_pty_out_fn on_out;
  cst_pty_exit_fn on_exit;
  void *userdata;
} cst_pty_hooks_t;

/* Process-wide hooks (WebUI SSE). Safe to call with NULL to clear. */
void cst_pty_set_hooks(const cst_pty_hooks_t *hooks);

typedef struct {
  const char *cwd; /* NULL = process cwd */
  int cols;        /* 0 → 80 */
  int rows;        /* 0 → 24 */
} cst_pty_open_opts_t;

/* Spawn an interactive shell on a new PTY. Writes a short opaque id into
 * id_out and the resolved shell path into shell_out (either may be NULL).
 * Returns 0 on success, -1 with err filled. */
int cst_pty_open(const cst_pty_open_opts_t *opts, char *id_out, size_t id_sz,
                 char *shell_out, size_t shell_sz, char *err, size_t err_sz);

/* Bytes to the PTY master (keyboard / paste). 0 / -1. */
int cst_pty_write(const char *id, const char *data, size_t n);

/* Window size (TIOCSWINSZ / ResizePseudoConsole). 0 / -1. */
int cst_pty_resize(const char *id, int cols, int rows);

/* End the session: kill the process group, wait the reader, free replay. */
int cst_pty_close(const char *id);

/* Non-zero while the child is still alive. */
int cst_pty_alive(const char *id);

/* How many sessions are open (including exited-but-retained ones). */
int cst_pty_count(void);

/* Close every session (WebUI teardown). */
void cst_pty_close_all(void);

/* Session metadata and listing (works for exited sessions until closed). */
int cst_pty_info(const char *id, cst_pty_info_t *out);
int cst_pty_list(cst_pty_info_t *out, int max);

/* Fetch replay bytes for a detached/refreshed view.
 * has_offset=1 asks for bytes starting at *offset (0 if unknown); when that
 * offset fell out of the replay ring, or offset is NULL/unknown, the oldest
 * retained bytes are returned and *reset=1 so the client clears its screen.
 * *replay must be freed() by the caller. */
int cst_pty_attach(const char *id, long long offset, int has_offset,
                   char **replay, size_t *replay_len,
                   unsigned long long *replay_offset,
                   unsigned long long *next_offset, int *reset,
                   cst_pty_info_t *info);

/* Resolve the PTY shell the same way open does (for tests / diagnostics).
 * Explicit HERMIT_PTY_SHELL / CST_PTY_SHELL overrides; otherwise the
 * embedded lazybox shell is required (no silent /bin/sh fallback). */
int cst_pty_resolve_shell(char *out, size_t out_sz);
/* Like resolve, plus interpreter name and whether it is in-process embedded. */
int cst_pty_resolve_shell_ex(char *out, size_t out_sz, int *embedded,
                             char *interpreter, size_t interpreter_sz,
                             char *err, size_t err_sz);

#ifdef __cplusplus
}
#endif

#endif /* CST_PTY_H */
