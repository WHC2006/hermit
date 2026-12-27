/* Regression tests for loop/transport guards and shell semantics:
 * 1. A stream cut AFTER partial deltas are delivered is never blindly retried
 *    (no duplicated answer, no replayed tool side effects).
 * 2. A stream cut BEFORE any byte was emitted still retries cleanly.
 * 3. Foreground run_shell blocks until completion and returns the real exit
 *    code, enforces timeouts (exit 124), and does not also enqueue a model
 *    "Background jobs finished" completion for its own result.
 * 4. evidence_read accepts job_id as an alias of evidence_id.
 * 5. Identical task-controls runtime notes are not appended every turn.
 */
#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_tools.h"
#include "cst_runtime.h"
#include "cst_util.h"
#include "os_compat.h"

#define CST_TEST_SOCKETS
#include "cst_test_util.h"

#include <ctype.h>
#include <curl/curl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static int nfail;
#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static test_sock_t g_lfd;
static atomic_int g_conn_count;   /* HTTP requests hitting /chat/completions */
static atomic_int g_mode;         /* 0 = cut after partial, 1 = clean cut, 2 = plain text */

static void send_all(test_sock_t fd, const char *s, size_t n) {
  while (n > 0) {
    long w = send(fd, s, (int)n, MSG_NOSIGNAL);
    if (w <= 0)
      return;
    s += w;
    n -= (size_t)w;
  }
}

static const char *find_content_length(const char *hdrs) {
  static const char key[] = "content-length:";
  for (const char *p = hdrs; *p; p++) {
    size_t i = 0;
    while (key[i] && tolower((unsigned char)p[i]) == (unsigned char)key[i])
      i++;
    if (key[i] == '\0')
      return p + (sizeof(key) - 1);
  }
  return NULL;
}

static void send_sse_text(test_sock_t fd, const char *text, int finish) {
  char payload[512];
  snprintf(payload, sizeof(payload),
           "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"%s\"},"
           "\"finish_reason\":null}]}\n\n", text);
  send_all(fd, payload, strlen(payload));
  if (finish) {
    const char *tail =
        "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    send_all(fd, tail, strlen(tail));
  }
}

static void *conn_main(void *arg) {
  test_sock_t fd = (test_sock_t)(intptr_t)arg;
  cst_buf_t req = {0};
  char tmp[4096];
  size_t hdr_end = 0;
  long need = 0;
  for (int i = 0; i < 50; i++) {
    long r = recv(fd, tmp, sizeof(tmp), 0);
    if (r <= 0)
      break;
    cst_buf_append(&req, tmp, (size_t)r);
    if (!hdr_end) {
      const char *e = strstr(req.buf, "\r\n\r\n");
      if (e) {
        hdr_end = (size_t)(e - req.buf) + 4;
        const char *cl = find_content_length(req.buf);
        need = cl ? atol(cl) : 0;
      }
    }
    if (hdr_end && (long)(req.len - hdr_end) >= need)
      break;
  }
  int m = atomic_load(&g_mode);
  if (m == 2) {
    const char *hdr =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Connection: close\r\n\r\n";
    send_all(fd, hdr, strlen(hdr));
    send_sse_text(fd, "all-good", 1);
  } else {
    int n = atomic_fetch_add(&g_conn_count, 1) + 1;
    const char *hdr =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Connection: close\r\n\r\n";
    send_all(fd, hdr, strlen(hdr));
    if (m == 0) {
      /* First attempt: emit partial text, then close without finish/[DONE]. */
      send_sse_text(fd, "partial-answer-", 0);
    } else {
      /* Clean-cut mode: emit nothing on first connection, full answer later. */
      if (n > 1) {
        send_sse_text(fd, "clean-retry-ok", 1);
        test_sock_close(fd);
        cst_buf_free(&req);
        return NULL;
      }
    }
  }
  test_sock_close(fd);
  cst_buf_free(&req);
  return NULL;
}

static void *server_main(void *p) {
  (void)p;
  for (;;) {
    test_sock_t fd = accept(g_lfd, NULL, NULL);
    if (fd == TEST_BAD_SOCK)
      return NULL;
    pthread_t th;
    if (pthread_create(&th, NULL, conn_main, (void *)(intptr_t)fd) == 0)
      pthread_detach(th);
    else
      test_sock_close(fd);
  }
  return NULL;
}

static cst_agent_t *make_agent(const char *ws, const char *sess,
                               const char *api_base) {
  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", ws);
  snprintf(cfg.session_path, sizeof(cfg.session_path), "%s", sess);
  snprintf(cfg.api_base, sizeof(cfg.api_base), "%s", api_base);
  snprintf(cfg.model, sizeof(cfg.model), "mock-model");
  snprintf(cfg.provider, sizeof(cfg.provider), "openai");
  cfg.protocol = CST_PROTO_NATIVE_EOS;
  cfg.max_steps = 4;
  cfg.headless = 1;
  cfg.auto_approve = 1;
  cfg.approval = CST_APPROVAL_YOLO;
  return cst_agent_create(&cfg);
}

static void test_stream_cut_guards(const char *root, const char *api_base) {
  /* Case A: partial delta already emitted -> NO retry. */
  atomic_store(&g_mode, 0);
  atomic_store(&g_conn_count, 0);
  char sess[1200];
  snprintf(sess, sizeof(sess), "%s/cut-partial.jsonl", root);
  cst_agent_t *a;
  a = make_agent(root, sess, api_base);
  char err[512] = {0};
  int rc = cst_agent_run_turn_ex(a, "say hi", NULL, err, sizeof(err));
  CHECK(rc != 0, "cut after partial output fails the request rather than looping");
  CHECK(atomic_load(&g_conn_count) == 1,
        "stream cut after partial output did NOT resend the request");
  CHECK(strstr(err, "stream cut off") != NULL,
        "error message explains the stream was cut off");
  cst_agent_destroy(a);

  /* Case B: nothing emitted on attempt 0 -> safe retry allowed. */
  atomic_store(&g_mode, 1);
  atomic_store(&g_conn_count, 0);
  snprintf(sess, sizeof(sess), "%s/cut-clean.jsonl", root);
  a = make_agent(root, sess, api_base);
  err[0] = 0;
  rc = cst_agent_run_turn_ex(a, "say hi", NULL, err, sizeof(err));
  CHECK(rc == 0, "stream cut before any output retries and succeeds");
  if (atomic_load(&g_conn_count) != 2)
    fprintf(stderr, "  clean-cut: conns=%d err=%s\n",
            atomic_load(&g_conn_count), err);
  CHECK(atomic_load(&g_conn_count) == 2, "clean cut retried exactly once");
  cst_agent_destroy(a);
}

static void test_foreground_shell_and_controls(const char *root,
                                               const char *api_base) {
  atomic_store(&g_mode, 2);
  char sess[1200];
  snprintf(sess, sizeof(sess), "%s/fg-shell.jsonl", root);
  cst_agent_t *a = make_agent(root, sess, api_base);
  CHECK(a != NULL, "agent for foreground shell tests");
  if (!a)
    return;

  cst_tool_ctx_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.workspace_root = root;
  ctx.agent = a;
  ctx.sandbox = 0;
  ctx.compact = 1; /* default tool profile path uses cst_runtime_shell */

  /* >250ms command must block and return its real text + exit 0, not a job JSON. */
  ctl_tool_call_t c;
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "run_shell");
  c.nargs = 1;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "cmd");
  c.args[0].value = "sleep 0.6; echo fg-real-output";
  c.args[0].value_len = strlen(c.args[0].value);
  cst_tool_result_t r;
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  CHECK(r.exit_code == 0, "foreground shell returns real exit code 0");
  CHECK(r.out && strstr(r.out, "fg-real-output") != NULL &&
            strstr(r.out, "\"job_id\"") == NULL,
        "foreground shell returns real stdout, not a running job snapshot");
  cst_tool_result_free(&r);

  cst_job_completion_t comps[16];
  CHECK(cst_runtime_take_completions(cst_agent_config(a)->runtime, comps, 16) == 0,
        "synchronous foreground job was not re-queued as a model completion");

  /* Nonzero exit code is preserved. */
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "run_shell");
  c.nargs = 1;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "cmd");
  c.args[0].value = "exit 7";
  c.args[0].value_len = strlen(c.args[0].value);
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  CHECK(r.exit_code == 7, "foreground shell preserves nonzero exit code");
  cst_tool_result_free(&r);

  /* Timeout kills the command and reports exit 124 + clear timeout note. */
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "run_shell");
  c.nargs = 2;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "cmd");
  c.args[0].value = "sleep 10";
  c.args[0].value_len = strlen(c.args[0].value);
  snprintf(c.args[1].key, sizeof(c.args[1].key), "timeout_ms");
  c.args[1].value = "400";
  c.args[1].value_len = strlen(c.args[1].value);
  memset(&r, 0, sizeof(r));
  double t0 = os_now_ms();
  cst_tool_run(&ctx, &c, &r);
  double elapsed = os_now_ms() - t0;
  CHECK(elapsed < 5000, "timed-out foreground command returns promptly");
  CHECK(r.exit_code == 124 && r.out && strstr(r.out, "timed out") != NULL,
        "timed-out foreground command reports exit 124 and timeout message");
  cst_tool_result_free(&r);

  /* Non-runtime path (sub-agent / compact==0) also honors timeout_ms. */
  ctx.compact = 0;
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "run_shell");
  c.nargs = 2;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "cmd");
  c.args[0].value = "sleep 10";
  c.args[0].value_len = strlen(c.args[0].value);
  snprintf(c.args[1].key, sizeof(c.args[1].key), "timeout_ms");
  c.args[1].value = "400";
  c.args[1].value_len = strlen(c.args[1].value);
  memset(&r, 0, sizeof(r));
  t0 = os_now_ms();
  cst_tool_run(&ctx, &c, &r);
  elapsed = os_now_ms() - t0;
  CHECK(elapsed < 5000 && r.exit_code == 124,
        "non-runtime run_shell honors timeout_ms and exits 124");
  cst_tool_result_free(&r);
  ctx.compact = 1;

  /* evidence_read accepts job_id as an alias (e.g. a background shell job). */
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "run_shell");
  c.nargs = 2;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "cmd");
  c.args[0].value = "echo bg-evidence-payload";
  c.args[0].value_len = strlen(c.args[0].value);
  snprintf(c.args[1].key, sizeof(c.args[1].key), "background");
  c.args[1].value = "true";
  c.args[1].value_len = strlen(c.args[1].value);
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  char job_id[64] = {0};
  if (r.out) {
    cJSON *j = cJSON_Parse(r.out);
    const char *id = j ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "job_id")) : NULL;
    if (id)
      snprintf(job_id, sizeof(job_id), "%s", id);
    cJSON_Delete(j);
  }
  cst_tool_result_free(&r);
  CHECK(job_id[0] != 0, "background shell returned a job_id");
  /* Drain completions after waiting so the run_turn below stays clean. */
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "job_wait");
  c.nargs = 1;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "job_id");
  c.args[0].value = job_id;
  c.args[0].value_len = strlen(c.args[0].value);
  memset(&r, 0, sizeof(r));
  if (job_id[0])
    cst_tool_run(&ctx, &c, &r);
  cst_tool_result_free(&r);
  (void)cst_runtime_take_completions(cst_agent_config(a)->runtime, comps, 16);

  if (job_id[0]) {
    memset(&c, 0, sizeof(c));
    snprintf(c.name, sizeof(c.name), "evidence_read");
    c.nargs = 1;
    snprintf(c.args[0].key, sizeof(c.args[0].key), "job_id");
    c.args[0].value = job_id;
    c.args[0].value_len = strlen(c.args[0].value);
    memset(&r, 0, sizeof(r));
    cst_tool_run(&ctx, &c, &r);
    CHECK(r.exit_code == 0 && r.out && strstr(r.out, "bg-evidence-payload"),
          "evidence_read works when caller passes job_id instead of evidence_id");
    cst_tool_result_free(&r);
  }

  /* Runtime permission notes appear only when flags change, never every turn. */
  char err[512] = {0};
  int rc1 = cst_agent_run_turn_ex(a, "first", NULL, err, sizeof(err));
  int rc2 = cst_agent_run_turn_ex(a, "second", NULL, err, sizeof(err));
  CHECK(rc1 == 0 && rc2 == 0, "two simple turns succeed");
  cst_session_t *s = cst_agent_session(a);
  int nctrl = 0;
  for (int i = 0; i < cst_session_count(s); i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (m->content && strstr(m->content, "Runtime task controls changed"))
      nctrl++;
  }
  CHECK(nctrl == 0, "no permission-change note is appended when flags unchanged");

  cst_runtime_controls(cst_agent_config(a)->runtime, 1, -1, -1);
  int rc3 = cst_agent_run_turn_ex(a, "now read only", NULL, err, sizeof(err));
  CHECK(rc3 == 0, "read-only turn completes");
  nctrl = 0;
  int has_ro = 0;
  for (int i = 0; i < cst_session_count(s); i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (m->content && strstr(m->content, "Runtime task controls changed")) {
      nctrl++;
      if (strstr(m->content, "read_only=true"))
        has_ro = 1;
    }
  }
  CHECK(nctrl == 1 && has_ro, "read_only change emits one authoritative note");

  cst_agent_run_turn_ex(a, "still read only", NULL, err, sizeof(err));
  nctrl = 0;
  for (int i = 0; i < cst_session_count(s); i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (m->content && strstr(m->content, "Runtime task controls changed"))
      nctrl++;
  }
  CHECK(nctrl == 1, "unchanged flags do not emit repeated permission notes");

  cst_agent_destroy(a);
}

int main(void) {
  test_sock_init();
  curl_global_init(CURL_GLOBAL_DEFAULT);
  g_lfd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t al = sizeof(addr);
  if (bind(g_lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
      listen(g_lfd, 16) != 0 ||
      getsockname(g_lfd, (struct sockaddr *)&addr, &al) != 0) {
    perror("listen");
    return 1;
  }
  char portbuf[32];
  snprintf(portbuf, sizeof(portbuf), "%u", (unsigned)ntohs(addr.sin_port));
  char api_base[256];
  snprintf(api_base, sizeof(api_base), "http://127.0.0.1:%s/v1", portbuf);
  pthread_t srv;
  pthread_create(&srv, NULL, server_main, NULL);

  char root[1024];
  if (test_tmpdir(root, sizeof(root), "loop-guards") != 0)
    return 1;
  setenv("XDG_CONFIG_HOME", root, 1);
  setenv("CST_MCP_WAIT_MS", "0", 1);
  setenv("CST_IDLE_RETRIES", "0", 1); /* count transport retries only */
  unsetenv("SHELL_TIMEOUT");

  test_stream_cut_guards(root, api_base);
  test_foreground_shell_and_controls(root, api_base);

  test_rmrf(root);
  if (nfail) {
    fprintf(stderr, "%d failure(s)\n", nfail);
    return 1;
  }
  puts("test_loop_guards: OK");
  return 0;
}
