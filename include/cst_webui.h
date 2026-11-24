#ifndef CST_WEBUI_H
#define CST_WEBUI_H

/* Engine HTTP + SSE API (--web): remote mirror of cst_agent_hooks_t.
 *
 * The turn runs on a worker thread; every live hook fires a Server-Sent
 * Event. Protocol: docs/webui.md / docs/webui-schema.md (cst-webui/1).
 * The binary embeds a minimal health page; a full SPA is an external client
 * served with --web-dev DIR. */

#include "cst_agent.h"
#include "cst_http.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What --web listens on when --web-port/CST_WEB_PORT says nothing (the
 * README and --help quote this number, so keep them in sync). */
#define CST_WEBUI_DEFAULT_PORT 8787

typedef struct {
  const char *host;  /* NULL = 127.0.0.1; "0.0.0.0" = every interface */
  int port;          /* 0 = pick a free port */
  const char *token; /* NULL = generate one when needed */
  const char *root;  /* serve static files from DIR instead of the
                        embedded health page (development / archived SPA) */
  int open_browser;  /* best-effort xdg-open / open / start */
  /* Prompt to run once at startup (--web -p ...); NULL = wait for the UI. */
  const char *prompt;
  int perm_timeout_s; /* how long a permission question waits (0 = 600) */
  /* The forge (POST /api/forge): the shell template and the store. NULL
   * means "probe": HERMIT_FORGE_SHELL / HERMIT_FORGE_ROOT, then the
   * defaults cst_forge_default_shell() and cst_forge_default_root() pick. */
  const char *forge_shell;
  const char *forge_root;
} cst_webui_opts_t;

/* Serve until interrupted (Ctrl+C) or the event stream asks to quit.
 * Returns the process exit code. */
int cst_webui_run(cst_agent_t *agent, const cst_webui_opts_t *opts);

/* --- embedded host (no socket, no loopback URL) ---------------------------
 *
 * A native shell (the Android APK, a desktop window) creates the session
 * once, then serves its own requests through cst_webui_request() and pumps
 * events with cst_webui_poll(). Nothing listens on a port and no child
 * process exists, so there is no URL to lose, no port to collide and no
 * cleartext traffic. */
typedef struct cst_webui_ctx cst_webui_ctx_t;

cst_webui_ctx_t *cst_webui_open(cst_agent_t *agent,
                               const cst_webui_opts_t *opts, char *err,
                               size_t err_sz);
/* One request, exactly as the HTTP route would answer it. resp is calloc'd
 * for the caller: cst_webui_response_free() it. Streaming routes (/api/events)
 * are refused with -1; poll events instead. */
int cst_webui_request(cst_webui_ctx_t *w, const cst_http_reqin_t *in,
                      cst_http_resp_t *resp);
void cst_webui_response_free(cst_http_resp_t *resp);

/* Next events after *cursor, as SSE frames already joined (one JSON object
 * per line group, see docs/webui.md). Returns the number of bytes written
 * to out (0 = nothing new). *cursor advances. */
size_t cst_webui_poll(cst_webui_ctx_t *w, unsigned long long *cursor,
                      char *out, size_t out_sz);
/* Start a turn from any thread; 0 = accepted. */
int cst_webui_turn(cst_webui_ctx_t *w, const char *text, char *err,
                   size_t err_sz);
int cst_webui_busy(cst_webui_ctx_t *w);
void cst_webui_cancel(cst_webui_ctx_t *w);
/* Free the session. Waits out a running turn; the agent stays the caller's. */
void cst_webui_close(cst_webui_ctx_t *w);

/* --- inside a native window (--app) --------------------------------------
 *
 * cst_webui_run() owns the process: it installs signal handlers and blocks.
 * A window owns it instead, so the same cst-webui/1 handlers are served by a
 * thread the window can stop when the user closes it. The URL is the loopback
 * one the window loads; nothing outside 127.0.0.1 can reach it, and the token
 * (when the host is not loopback) rides in the fragment the page reads.
 *
 * Begin starts listening and emits the first state; End stops and frees.
 * Returns 0 on success, -1 with err filled. */
int cst_webui_serve_begin(cst_webui_ctx_t *w, const cst_webui_opts_t *opts,
                          char *url, size_t url_sz, char *err, size_t err_sz);
void cst_webui_serve_end(cst_webui_ctx_t *w);

#ifdef __cplusplus
}
#endif

#endif /* CST_WEBUI_H */
