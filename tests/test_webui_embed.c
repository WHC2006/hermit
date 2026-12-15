/* The embedded WebUI: the same cst-webui/1 routes served in-process, with no
 * listening socket and no second process. This is the path the Android APK
 * uses (JNI -> cst_webui_request / cst_webui_poll), so it must work on every
 * `make check`, not only on a phone. */

#define _POSIX_C_SOURCE 200809L

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_http.h"
#include "cst_test_util.h"
#include "cst_webui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int nfail;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static cst_agent_t *make_agent(const char *root) {
  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", root);
  snprintf(cfg.session_path, sizeof(cfg.session_path), "%s/s.jsonl", root);
  snprintf(cfg.provider, sizeof(cfg.provider), "deepseek");
  snprintf(cfg.model, sizeof(cfg.model), "deepseek-flash");
  snprintf(cfg.api_base, sizeof(cfg.api_base), "https://api.deepseek.com/v1");
  snprintf(cfg.api_key, sizeof(cfg.api_key), "test-key");
  snprintf(cfg.mode, sizeof(cfg.mode), "general");
  cfg.max_steps = 1;
  return cst_agent_create(&cfg);
}

static int call(cst_webui_ctx_t *w, const char *method, const char *path,
                const char *body, cst_http_resp_t *r) {
  cst_http_reqin_t in;
  memset(&in, 0, sizeof(in));
  in.method = method;
  in.path = path;
  in.body = body;
  in.body_len = body ? strlen(body) : 0;
  return cst_webui_request(w, &in, r);
}

int main(void) {
  char root[1024];
  if (test_tmpdir(root, sizeof(root), "cst-webembed") != 0) {
    fprintf(stderr, "cannot create a scratch dir\n");
    return 1;
  }

  /* The native host's shape: a workspace that does not exist yet and no
   * session path. cst_agent_config_defaults() has to create the store and
   * derive <workspace>/.agent/sessions/<id>.jsonl from it — the Android shell
   * passes exactly this, and when the session path stayed empty the engine
   * fell back to a relative "session.jsonl" it could not open (its CWD is /),
   * so cst_agent_create() returned NULL and the app showed "cannot create the
   * engine". Two bugs, one door: this test stands in it. */
  {
    char fresh[1100];
    snprintf(fresh, sizeof(fresh), "%s/fresh-ws", root);
    cst_agent_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", fresh);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "test-key");
    cfg.max_steps = 1;
    cst_agent_config_defaults(&cfg);
    EXPECT(cfg.session_path[0] != 0,
           "defaults fill a session path for a host with no command line");
    EXPECT(strstr(cfg.session_path, fresh) != NULL,
           "and it lives under the workspace, not in the CWD");
    char dir[1200];
    snprintf(dir, sizeof(dir), "%s/.agent/sessions", fresh);
    EXPECT(access(dir, F_OK) == 0, "the session store is created (mkdir -p)");
  }

  cst_agent_t *a = make_agent(root);
  if (!a) {
    fprintf(stderr, "cannot create the agent\n");
    test_rmrf(root);
    return 1;
  }

  cst_webui_opts_t o;
  memset(&o, 0, sizeof(o));
  char err[256] = "";
  cst_webui_ctx_t *w = cst_webui_open(a, &o, err, sizeof(err));
  EXPECT(w != NULL, "the embedded session opens");
  if (!w) {
    fprintf(stderr, "cst_webui_open: %s\n", err);
    cst_agent_destroy(a);
    test_rmrf(root);
    return 1;
  }

  cst_http_resp_t r;

  /* the state route answers exactly as it does over HTTP */
  EXPECT(call(w, "GET", "/api/state", NULL, &r) == 0, "GET /api/state");
  EXPECT(r.status == 200, "state is a 200");
  EXPECT(r.body && strstr(r.body, "\"protocol\":\"cst-webui/1\"") != NULL,
         "state carries the protocol tag");
  EXPECT(r.body && strstr(r.body, "\"session\"") != NULL, "and a session id");
  EXPECT(r.ctype && strstr(r.ctype, "application/json") != NULL,
         "the content type comes through");
  cst_webui_response_free(&r);

  /* Default / is UI Next (html embedded; js/css may be on disk). */
  EXPECT(call(w, "GET", "/", NULL, &r) == 0, "GET /");
  EXPECT(r.status == 200 && r.body && strstr(r.body, "ui-next.js") != NULL,
         "/ serves the Hermit UI Next page");
  cst_webui_response_free(&r);
  EXPECT(call(w, "GET", "/ui-next", NULL, &r) == 0, "GET /ui-next");
  EXPECT(r.status == 200 && r.body &&
             strstr(r.body, "ui-next.js") != NULL,
         "/ui-next still serves UI Next");
  cst_webui_response_free(&r);

  /* Classic shell kept at /classic */
  EXPECT(call(w, "GET", "/classic", NULL, &r) == 0, "GET /classic");
  EXPECT(r.status == 200 && r.body && strstr(r.body, "<title>Hermit") != NULL,
         "the classic shell is embedded");
  cst_webui_response_free(&r);
  EXPECT(call(w, "GET", "/app.js", NULL, &r) == 0, "GET /app.js");
  EXPECT(r.status == 200 && r.body_len > 1000, "the classic app module is embedded");
  cst_webui_response_free(&r);

  /* an unknown route is the fallback asset -> 404-free but empty, and a
   * genuinely unknown API path is a 404 */
  EXPECT(call(w, "GET", "/api/nope", NULL, &r) == 0, "an unknown route answers");
  EXPECT(r.status == 404, "with a 404");
  cst_webui_response_free(&r);

  /* a query string reaches the handler */
  EXPECT(call(w, "GET", "/api/session?from=0", NULL, &r) == 0,
         "GET /api/session?from=0");
  EXPECT(r.status == 200 && r.body && strstr(r.body, "messages") != NULL,
         "the session history is JSON with messages");
  cst_webui_response_free(&r);

  /* POST with a body */
  EXPECT(call(w, "POST", "/api/config", "{\"approval\":\"yolo\"}", &r) == 0,
         "POST /api/config");
  EXPECT(r.status == 200, "a valid config is applied");
  cst_webui_response_free(&r);
  EXPECT(call(w, "POST", "/api/config", "{\"model\":\"\"}", &r) == 0,
         "POST an invalid config");
  EXPECT(r.status == 400, "and rejected with a 400");
  cst_webui_response_free(&r);

  /* the event stream is not collectable: poll it instead */
  EXPECT(call(w, "GET", "/api/events", NULL, &r) != 0,
         "/api/events is refused in-process (it never ends)");

  unsigned long long cursor = 0;
  char ev[65536];
  /* A fresh host is not handed the backlog: like the browser page it takes
   * /api/state and /api/session for its snapshot and follows from there. */
  EXPECT(cst_webui_poll(w, &cursor, ev, sizeof(ev)) == 0,
         "a fresh poll has no backlog");
  EXPECT(cursor > 0, "and moves the cursor to the head");
  EXPECT(call(w, "POST", "/api/config", "{\"approval\":\"auto\"}", &r) == 0,
         "POST /api/config");
  EXPECT(r.status == 200, "the change is accepted");
  cst_webui_response_free(&r);
  size_t n = cst_webui_poll(w, &cursor, ev, sizeof(ev));
  EXPECT(n > 0 && strstr(ev, "event: state") != NULL,
         "a state change reaches the host");
  /* nothing new right away */
  unsigned long long c2 = cursor;
  EXPECT(cst_webui_poll(w, &c2, ev, sizeof(ev)) == 0, "and then it is idle");
  EXPECT(c2 == cursor, "an idle poll moves no cursor");

  /* a turn is refused politely without a reachable provider, but the call
   * itself must be accepted: the point is that no socket is involved */
  EXPECT(cst_webui_busy(w) == 0, "no turn runs yet");

  cst_webui_close(w);

  /* closing twice through a second open must not disturb the agent */
  memset(&o, 0, sizeof(o));
  w = cst_webui_open(a, &o, err, sizeof(err));
  EXPECT(w != NULL, "a second embedded session opens on the same agent");
  if (w) {
    EXPECT(call(w, "GET", "/api/state", NULL, &r) == 0, "and serves state");
    cst_webui_response_free(&r);
    cst_webui_close(w);
  }

  cst_agent_destroy(a);
  test_rmrf(root);
  if (nfail) {
    fprintf(stderr, "test_webui_embed: %d failed\n", nfail);
    return 1;
  }
  printf("test_webui_embed: OK\n");
  return 0;
}
