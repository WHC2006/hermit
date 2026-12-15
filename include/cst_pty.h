#ifndef CST_PTY_H
#define CST_PTY_H

/* Interactive PTY sessions for the WebView terminal.
 *
 * Hermit owns the PTY master (posix_openpt / Android /dev/ptmx, or Windows
 * ConPTY). The slave runs a spawned shell — preferably lazybox `sh` beside
 * the executable or on PATH (never an in-process lb_shell_run_fds embed).
 * Bytes and resize go through this API; the WebUI bridges them to the SPA. */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*cst_pty_out_fn)(const char *id, const char *data, size_t n,
                               void *ud);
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

/* End the session: close master, kill the child, wait the reader. */
int cst_pty_close(const char *id);

/* Non-zero while the child is still alive. */
int cst_pty_alive(const char *id);

/* How many sessions are open. */
int cst_pty_count(void);

/* Close every session (WebUI teardown). */
void cst_pty_close_all(void);

/* Resolve the PTY shell the same way open does (for tests / diagnostics).
 * Prefer CST_PTY_SHELL → lazybox beside exe / on PATH → os_resolve_shell. */
int cst_pty_resolve_shell(char *out, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif /* CST_PTY_H */
