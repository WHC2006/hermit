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
#include "cst_sandbox.h"
#include "cst_subagent.h"
#include "cst_tools.h"
#include "cst_runtime.h"
#include "cst_util.h"
#include "os_compat.h"

#define CST_TEST_SOCKETS
#include "cst_test_util.h"

#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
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
static char g_wp6_tool[64];
static char g_wp6_args[1024];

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
  if (m >= 5) {
    int n = atomic_fetch_add(&g_conn_count, 1) + 1;
    const char *hdr =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Connection: close\r\n\r\n";
    send_all(fd, hdr, strlen(hdr));
    if (n == 1) {
      cJSON *root = cJSON_CreateObject();
      cJSON *cs = cJSON_AddArrayToObject(root, "choices");
      cJSON *c0 = cJSON_CreateObject();
      cJSON_AddNumberToObject(c0, "index", 0);
      cJSON *delta = cJSON_AddObjectToObject(c0, "delta");
      cJSON *tcs = cJSON_AddArrayToObject(delta, "tool_calls");
      cJSON *tc = cJSON_CreateObject();
      cJSON_AddNumberToObject(tc, "index", 0);
      cJSON_AddStringToObject(tc, "id", "call_wp6");
      cJSON_AddStringToObject(tc, "type", "function");
      cJSON *fn = cJSON_AddObjectToObject(tc, "function");
      cJSON_AddStringToObject(fn, "name", g_wp6_tool);
      cJSON_AddStringToObject(fn, "arguments", g_wp6_args);
      cJSON_AddItemToArray(tcs, tc);
      cJSON_AddItemToArray(cs, c0);
      cJSON_AddNullToObject(c0, "finish_reason");
      char *js = cJSON_PrintUnformatted(root);
      cst_buf_t frame = {0};
      cst_buf_printf(&frame, "data: %s\n\n", js ? js : "{}");
      const char *tail =
          "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
          "\"tool_calls\"}]}\n\n"
          "data: [DONE]\n\n";
      cst_buf_puts(&frame, tail);
      send_all(fd, frame.buf ? frame.buf : "", frame.len);
      cst_buf_free(&frame);
      free(js);
      cJSON_Delete(root);
    } else {
      send_sse_text(fd, "wp6-turn-done", 1);
    }
    test_sock_close(fd);
    cst_buf_free(&req);
    return NULL;
  }
  if (m == 4) {
    int n = atomic_fetch_add(&g_conn_count, 1) + 1;
    const char *hdr =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Connection: close\r\n\r\n";
    send_all(fd, hdr, strlen(hdr));
    if (n == 1) {
      const char *call =
          "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
          "\"id\":\"call_wp5_sh\",\"type\":\"function\",\"function\":{\"name\":"
          "\"run_shell\",\"arguments\":\"{\\\"cmd\\\":\\\"touch scoped_shell_escape_marker\\\"}\"}}]},\"finish_reason\":null}]}\n\n"
          "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
          "\"tool_calls\"}]}\n\n"
          "data: [DONE]\n\n";
      send_all(fd, call, strlen(call));
    } else {
      send_sse_text(fd, "scoped-shell-done", 1);
    }
    test_sock_close(fd);
    cst_buf_free(&req);
    return NULL;
  }
  if (m == 3) {
    int n = atomic_fetch_add(&g_conn_count, 1) + 1;
    const char *hdr =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Connection: close\r\n\r\n";
    send_all(fd, hdr, strlen(hdr));
    if (n == 1) {
      const char *call =
          "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
          "\"id\":\"call_wp4_deny\",\"type\":\"function\",\"function\":{\"name\":"
          "\"write_file\",\"arguments\":\"{\\\"path\\\":\\\"wp4_denied.txt\\\","
          "\\\"content\\\":\\\"nope\\\"}\"}}]},\"finish_reason\":null}]}\n\n"
          "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
          "\"tool_calls\"}]}\n\n"
          "data: [DONE]\n\n";
      send_all(fd, call, strlen(call));
    } else {
      send_sse_text(fd, "deny-turn-done", 1);
    }
    test_sock_close(fd);
    cst_buf_free(&req);
    return NULL;
  }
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

static int deny_perm_cb(const char *tool_name, const char *detail,
                        const char *preview, void *ud) {
  (void)tool_name; (void)detail; (void)preview; (void)ud;
  return CST_PERM_DENY;
}

typedef struct { volatile int *flag; } cancel_setter_t;
static void *cancel_setter_thread(void *p) {
  cancel_setter_t *cs = p;
  struct timespec nap = {0, 300 * 1000 * 1000};
  nanosleep(&nap, NULL);
  *cs->flag = 1;
  return NULL;
}

static void test_wp4_denied_cancel_and_evidence(const char *root,
                                                const char *api_base) {
  /* 1. A permission-denied write_file must not write evidence or failures. */
  atomic_store(&g_mode, 3);
  atomic_store(&g_conn_count, 0);
  char sess[1200];
  snprintf(sess, sizeof(sess), "%s/wp4-deny.jsonl", root);
  cst_agent_t *a = make_agent(root, sess, api_base);
  CHECK(a != NULL, "agent for deny test");
  if (!a)
    return;
  cst_agent_config_mut(a)->auto_approve = 0;
  cst_agent_config_mut(a)->approval = CST_APPROVAL_ASK;
  cst_agent_config_mut(a)->confirm_write = 1;
  cst_agent_hooks_t hooks;
  memset(&hooks, 0, sizeof(hooks));
  hooks.on_permission = deny_perm_cb;
  char err[512] = {0};
  int rc = cst_agent_run_turn_ex(a, "write denied file", &hooks, err, sizeof(err));
  CHECK(rc == 0, "turn with denied write finishes cleanly");
  CHECK(atomic_load(&g_conn_count) >= 2, "denied turn reached next LLM step");
  char denied_path[1200];
  snprintf(denied_path, sizeof(denied_path), "%s/wp4_denied.txt", root);
  CHECK(access(denied_path, F_OK) != 0, "denied write_file never touched disk");
  cst_runtime_t *rt = cst_agent_config(a)->runtime;
  char *js = cst_runtime_json(rt);
  cJSON *j = js ? cJSON_Parse(js) : NULL;
  const cJSON *ev = j ? cJSON_GetObjectItemCaseSensitive(j, "evidence_count") : NULL;
  const cJSON *ft = j ? cJSON_GetObjectItemCaseSensitive(j, "failed_tools") : NULL;
  CHECK(cJSON_IsNumber(ev) && ev->valueint == 0 &&
            cJSON_IsNumber(ft) && ft->valueint == 0,
        "denied call added neither evidence nor failed_tools");
  cJSON_Delete(j);
  free(js);
  char ferr[256];
  CHECK(!cst_runtime_finish(rt, "completed", "nothing failed", 0, ferr,
                            sizeof(ferr)),
        "denied call did not set last_failure");
  cst_agent_destroy(a);
  atomic_store(&g_mode, 2);

  /* 2. Foreground shell Esc cancel on non-interruptible job, startup failure
   *    when paused, and large output full-artifact range reads. */
  snprintf(sess, sizeof(sess), "%s/wp4-fg.jsonl", root);
  a = make_agent(root, sess, api_base);
  CHECK(a != NULL, "agent for wp4 fg shell tests");
  if (!a)
    return;
  rt = cst_agent_config(a)->runtime;
  cst_tool_ctx_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.workspace_root = root;
  ctx.agent = a;
  ctx.sandbox = 0;
  ctx.compact = 1;

  ctl_tool_call_t c;
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "run_shell");
  c.nargs = 1;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "cmd");
  c.args[0].value = "sleep 30";
  c.args[0].value_len = strlen(c.args[0].value);
  volatile int cancel_var = 0;
  ctx.cancel_flag = &cancel_var;
  cancel_setter_t cs = {&cancel_var};
  pthread_t cth;
  double t0 = os_now_ms();
  pthread_create(&cth, NULL, cancel_setter_thread, &cs);
  cst_tool_result_t r;
  memset(&r, 0, sizeof(r));
  int crc = cst_runtime_shell(&ctx, &c, &r);
  double elapsed = os_now_ms() - t0;
  pthread_join(cth, NULL);
  ctx.cancel_flag = NULL;
  CHECK(crc == 0 && elapsed < 3000 && r.exit_code == 130 &&
            r.out && strstr(r.out, "cancelled by user"),
        "foreground non-interruptible shell cancelled promptly with exit 130");
  cst_tool_result_free(&r);

  CHECK(!cst_runtime_controls(rt, -1, -1, 1), "pause controls ok");
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "run_shell");
  c.nargs = 1;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "cmd");
  c.args[0].value = "echo should-not-run";
  c.args[0].value_len = strlen(c.args[0].value);
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  CHECK(r.exit_code != 0 && r.out && strstr(r.out, "error:"),
        "paused runtime shell returns explicit error and nonzero exit");
  cst_tool_result_free(&r);
  CHECK(!cst_runtime_controls(rt, -1, -1, 0), "resume controls ok");

  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "run_shell");
  c.nargs = 1;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "cmd");
  c.args[0].value = "i=0; while [ $i -lt 60000 ]; do printf '0123456789\\n'; i=$((i+1)); done";
  c.args[0].value_len = strlen(c.args[0].value);
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  CHECK(r.exit_code == 0 && r.out && strstr(r.out, "full output saved") &&
            strstr(r.out, "evidence_id=\""),
        "large foreground shell hints at full output evidence_id");
  char jid[64] = {0};
  if (r.out) {
    const char *p = strstr(r.out, "evidence_id=\"");
    if (p) {
      p += strlen("evidence_id=\"");
      const char *q = strchr(p, '"');
      if (q && (size_t)(q - p) < sizeof(jid)) {
        memcpy(jid, p, (size_t)(q - p));
        jid[q - p] = 0;
      }
    }
  }
  cst_tool_result_free(&r);
  CHECK(jid[0] != 0, "extracted full-output evidence_id");

  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "evidence_read");
  c.nargs = 3;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "evidence_id");
  c.args[0].value = jid;
  c.args[0].value_len = strlen(jid);
  snprintf(c.args[1].key, sizeof(c.args[1].key), "offset");
  c.args[1].value = "0";
  c.args[1].value_len = 1;
  snprintf(c.args[2].key, sizeof(c.args[2].key), "limit");
  c.args[2].value = "22";
  c.args[2].value_len = 2;
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  size_t total = 0;
  const char *tp = r.out ? strstr(r.out, " total=") : NULL;
  if (tp)
    total = (size_t)atol(tp + 7);
  CHECK(r.exit_code == 0 && r.out && strstr(r.out, "0123456789\n") && total == 660000,
        "evidence_read offset=0 reads artifact head with total size");
  cst_tool_result_free(&r);

  char offbuf[32];
  snprintf(offbuf, sizeof(offbuf), "%zu", total - 11);
  c.args[1].value = offbuf;
  c.args[1].value_len = strlen(offbuf);
  c.args[2].value = "11";
  c.args[2].value_len = 2;
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  const char *nl = r.out ? strstr(r.out, "]\n") : NULL;
  CHECK(r.exit_code == 0 && nl && !strcmp(nl + 2, "0123456789\n"),
        "evidence_read near-end offset reads exact tail bytes");
  cst_tool_result_free(&r);

  snprintf(offbuf, sizeof(offbuf), "%zu", total + 50);
  c.args[1].value = offbuf;
  c.args[1].value_len = strlen(offbuf);
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  CHECK(r.exit_code == 0 && r.out && strstr(r.out, "end of data"),
        "evidence_read past EOF returns explicit end-of-data note");
  cst_tool_result_free(&r);

  c.nargs = 1;
  c.args[0].value = "evidence-99999-99999";
  c.args[0].value_len = strlen(c.args[0].value);
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  CHECK(r.exit_code == 1 && r.out && strstr(r.out, "error: evidence unavailable"),
        "evidence_read unknown id returns exit 1 and error text");
  cst_tool_result_free(&r);

  cst_agent_destroy(a);
}

static char g_wp5_tool_out[8192];
static int g_wp5_tool_exit;
static void wp5_on_tool_result(const ctl_tool_call_t *c, const char *out,
                               size_t out_len, int exit_code, void *ud) {
  (void)c; (void)ud;
  size_t n = out_len < sizeof(g_wp5_tool_out) - 1 ? out_len : sizeof(g_wp5_tool_out) - 1;
  if (out && n) memcpy(g_wp5_tool_out, out, n);
  g_wp5_tool_out[n] = 0;
  g_wp5_tool_exit = exit_code;
}

static void test_wp5_scoped_shell_sandbox(const char *root, const char *api_base) {
  const char *old_cs = getenv("CST_SANDBOX");
  const char *old_hs = getenv("HERMIT_SANDBOX");
  char save_cs[64] = {0}, save_hs[64] = {0};
  if (old_cs) snprintf(save_cs, sizeof(save_cs), "%s", old_cs);
  if (old_hs) snprintf(save_hs, sizeof(save_hs), "%s", old_hs);

  unsetenv("HERMIT_SANDBOX");
  setenv("CST_SANDBOX", "off", 1);
  cst_sandbox_reprobe();
  CHECK(cst_sandbox_probe() == CST_SANDBOX_NONE, "CST_SANDBOX=off disables sandbox");

  atomic_store(&g_mode, 4);
  atomic_store(&g_conn_count, 0);
  char sess[1200];
  snprintf(sess, sizeof(sess), "%s/wp5-scoped.jsonl", root);
  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", root);
  snprintf(cfg.session_path, sizeof(cfg.session_path), "%s", sess);
  snprintf(cfg.api_base, sizeof(cfg.api_base), "%s", api_base);
  snprintf(cfg.model, sizeof(cfg.model), "mock-model");
  snprintf(cfg.provider, sizeof(cfg.provider), "openai");
  snprintf(cfg.worker_scope, sizeof(cfg.worker_scope), "[\"src\"]");
  cfg.protocol = CST_PROTO_NATIVE_EOS;
  cfg.headless = 1;
  cfg.auto_approve = 1;
  cfg.approval = CST_APPROVAL_YOLO;
  cst_agent_t *a = cst_agent_create(&cfg);
  CHECK(a != NULL, "scoped worker agent created");
  if (a) {
    cst_agent_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.on_tool_result = wp5_on_tool_result;
    g_wp5_tool_out[0] = 0;
    char err[512] = {0};
    int rc = cst_agent_run_turn_ex(a, "touch a marker", &hooks, err, sizeof(err));
    CHECK(rc == 0, "scoped shell refusal turn completes");
    CHECK(strstr(g_wp5_tool_out, "requires an OS sandbox") != NULL &&
              g_wp5_tool_exit != 0,
          "scoped run_shell denied when OS sandbox disabled");
    char marker[1200];
    snprintf(marker, sizeof(marker), "%s/scoped_shell_escape_marker", root);
    CHECK(access(marker, F_OK) != 0, "refused scoped shell never executed command");
    cst_agent_destroy(a);
  }
  atomic_store(&g_mode, 2);

  if (save_cs[0]) setenv("CST_SANDBOX", save_cs, 1); else unsetenv("CST_SANDBOX");
  if (save_hs[0]) setenv("HERMIT_SANDBOX", save_hs, 1); else unsetenv("HERMIT_SANDBOX");
  cst_sandbox_reprobe();
}

static char g_wp6_out[16384];
static int g_wp6_exit;
static int g_wp6_perm_calls;
static void wp6_on_result(const ctl_tool_call_t *c, const char *out,
                          size_t n, int exit_code, void *ud) {
  (void)c; (void)ud;
  size_t k = n < sizeof(g_wp6_out) - 1 ? n : sizeof(g_wp6_out) - 1;
  if (out && k)
    memcpy(g_wp6_out, out, k);
  g_wp6_out[k] = 0;
  g_wp6_exit = exit_code;
}
static int wp6_perm_cb(const char *t, const char *d, const char *p, void *ud) {
  (void)t; (void)d; (void)p; (void)ud;
  g_wp6_perm_calls++;
  return CST_PERM_DENY;
}
static int rt_json_int(cst_runtime_t *rt, const char *key) {
  char *s = cst_runtime_json(rt);
  cJSON *j = s ? cJSON_Parse(s) : NULL;
  const cJSON *v = j ? cJSON_GetObjectItemCaseSensitive(j, key) : NULL;
  int r = cJSON_IsNumber(v) ? v->valueint : -1;
  cJSON_Delete(j);
  free(s);
  return r;
}
static int count_wt_dirs(const char *root) {
  char p[1200];
  snprintf(p, sizeof(p), "%s/.agent/v2", root);
  DIR *d = opendir(p);
  if (!d)
    return 0;
  int n = 0;
  struct dirent *e;
  while ((e = readdir(d)) != NULL)
    if (strncmp(e->d_name, "wt-", 3) == 0)
      n++;
  closedir(d);
  return n;
}

static void run_wp6_tool_turn(const char *root, const char *api_base,
                              const char *tag, const char *tool,
                              const char *args, int plan, int ro,
                              int ro_shell, int yolo, int *perm_calls_out) {
  atomic_store(&g_mode, 5);
  atomic_store(&g_conn_count, 0);
  snprintf(g_wp6_tool, sizeof(g_wp6_tool), "%s", tool);
  snprintf(g_wp6_args, sizeof(g_wp6_args), "%s", args);
  char sess[1200], mark[64];
  snprintf(mark, sizeof(mark), "%.60s", tag);
  for (char *p = mark; *p; p++)
    if (!isalnum((unsigned char)*p))
      *p = '_';
  snprintf(sess, sizeof(sess), "%s/wp6-%s.jsonl", root, mark);
  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", root);
  snprintf(cfg.session_path, sizeof(cfg.session_path), "%s", sess);
  snprintf(cfg.api_base, sizeof(cfg.api_base), "%s", api_base);
  snprintf(cfg.model, sizeof(cfg.model), "mock-model");
  snprintf(cfg.provider, sizeof(cfg.provider), "openai");
  cfg.protocol = CST_PROTO_NATIVE_EOS;
  cfg.max_steps = 4;
  cfg.headless = 1;
  cfg.plan_mode = plan;
  cfg.read_only = ro;
  cfg.read_only_shell = ro_shell;
  cfg.auto_approve = yolo;
  cfg.approval = yolo ? CST_APPROVAL_YOLO : CST_APPROVAL_ASK;
  cfg.confirm_shell = 1;
  cfg.confirm_write = 1;
  cfg.confirm_net = 1;
  cst_agent_t *a = cst_agent_create(&cfg);
  CHECK(a != NULL, "wp6 agent created");
  if (!a)
    return;
  g_wp6_out[0] = 0;
  g_wp6_exit = 0;
  g_wp6_perm_calls = 0;
  cst_agent_hooks_t hooks;
  memset(&hooks, 0, sizeof(hooks));
  hooks.on_tool_result = wp6_on_result;
  hooks.on_permission = wp6_perm_cb;
  char err[512] = {0};
  int rc = cst_agent_run_turn_ex(a, "run the requested tool", &hooks, err, sizeof(err));
  if (perm_calls_out)
    *perm_calls_out = g_wp6_perm_calls;
  CHECK(rc == 0, "wp6 tool turn completed without transport error");
  cst_agent_destroy(a);
  atomic_store(&g_mode, 2);
}

static void test_wp6_permissions_and_read_only_shell(const char *root,
                                                     const char *api_base) {
  cst_subagent_register_tool(root);

  /* 1. Plan mode refuses download (perm NET but mutating) and never writes. */
  run_wp6_tool_turn(root, api_base, "plan_dl", "download",
                    "{\"url\":\"http://127.0.0.1:1/a.zip\",\"path\":\"wp6_plan_dl.zip\"}",
                    1, 0, 0, 1, NULL);
  CHECK(strstr(g_wp6_out, "Plan mode is on") != NULL && g_wp6_exit != 0,
        "Plan mode refuses download with Plan mode message");
  char p[1300];
  snprintf(p, sizeof(p), "%s/wp6_plan_dl.zip", root);
  CHECK(access(p, F_OK) != 0, "Plan mode download created no file");

  /* 2. Plan mode refuses worker_start kind=edit; no worktree is created. */
  int wt_before = count_wt_dirs(root);
  run_wp6_tool_turn(root, api_base, "plan_wk", "worker_start",
                    "{\"kind\":\"edit\",\"prompt\":\"edit a.txt\",\"files\":[\"a.txt\"]}",
                    1, 0, 0, 1, NULL);
  CHECK(strstr(g_wp6_out, "Plan mode is on") != NULL && g_wp6_exit != 0,
        "Plan mode refuses mutating worker_start");
  CHECK(count_wt_dirs(root) == wt_before,
        "Plan mode worker_start left no worktree behind");

  /* 2b. Direct tool entry self-defense for mutating workers in read_only. */
  {
    cst_agent_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", root);
    snprintf(cfg.session_path, sizeof(cfg.session_path), "%s/wp6-selfdef.jsonl", root);
    snprintf(cfg.model, sizeof(cfg.model), "mock-model");
    cfg.read_only = 1;
    cst_agent_t *a = cst_agent_create(&cfg);
    CHECK(a != NULL, "read_only agent for worker self-defense");
    if (a) {
      cst_tool_ctx_t ctx;
      memset(&ctx, 0, sizeof(ctx));
      ctx.workspace_root = root;
      ctx.agent = a;
      ctl_tool_call_t c;
      memset(&c, 0, sizeof(c));
      snprintf(c.name, sizeof(c.name), "worker_start");
      struct { const char *k, *v; } kv[] = {
          {"kind", "edit"}, {"prompt", "do edit"}, {"files", "[\"a.txt\"]" }};
      for (int i = 0; i < 3; i++) {
        snprintf(c.args[i].key, sizeof(c.args[i].key), "%s", kv[i].k);
        c.args[i].value = (char *)kv[i].v;
        c.args[i].value_len = strlen(kv[i].v);
      }
      c.nargs = 3;
      cst_tool_result_t r;
      cst_tool_run(&ctx, &c, &r);
      CHECK(r.exit_code != 0 && r.out && strstr(r.out, "mutating workers") != NULL,
            "async_worker_tool self-defense rejects edit kind in read_only");
      cst_tool_result_free(&r);
      cst_agent_destroy(a);
    }
  }

  /* 3. read_only_shell whitelist: runs without confirmation and zero mutations. */
  int perms = -1;
  run_wp6_tool_turn(root, api_base, "rosafe_ls", "run_shell", "{\"cmd\":\"ls\"}",
                    0, 1, 1, 0, &perms);
  CHECK(g_wp6_exit == 0 && perms == 0,
        "read_only_shell whitelisted ls runs with exit 0 and no prompt");
  run_wp6_tool_turn(root, api_base, "rosafe_echo", "run_shell",
                    "{\"cmd\":\"echo wp6_ro_marker\"}", 0, 1, 1, 0, &perms);
  CHECK(g_wp6_exit == 0 && strstr(g_wp6_out, "wp6_ro_marker") != NULL &&
            perms == 0,
        "read_only_shell whitelisted echo runs without confirmation");
  {
    /* Verify runtime mutations stay 0 for safe commands via a direct exec check:
     * rt_json_int already verified per-turn below for non-safe commands; check
     * a dedicated runtime-owning agent for exact mutation counter. */
    cst_agent_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", root);
    snprintf(cfg.session_path, sizeof(cfg.session_path), "%s/wp6-mut.jsonl", root);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "%s", api_base);
    snprintf(cfg.model, sizeof(cfg.model), "mock-model");
    snprintf(cfg.provider, sizeof(cfg.provider), "openai");
    cfg.protocol = CST_PROTO_NATIVE_EOS;
    cfg.max_steps = 4;
    cfg.headless = 1;
    cfg.read_only = 1;
    cfg.read_only_shell = 1;
    cfg.confirm_shell = 1;
    cst_agent_t *a = cst_agent_create(&cfg);
    CHECK(a != NULL, "agent for read_only_shell mutation check");
    if (a) {
      cst_runtime_t *rt = cst_agent_config(a)->runtime;
      int m0 = rt_json_int(rt, "mutations");
      atomic_store(&g_mode, 5);
      atomic_store(&g_conn_count, 0);
      snprintf(g_wp6_tool, sizeof(g_wp6_tool), "run_shell");
      snprintf(g_wp6_args, sizeof(g_wp6_args), "{\"cmd\":\"echo mcheck\"}");
      g_wp6_out[0] = 0;
      g_wp6_perm_calls = 0;
      cst_agent_hooks_t hooks = {0};
      hooks.on_tool_result = wp6_on_result;
      hooks.on_permission = wp6_perm_cb;
      char err[256] = {0};
      cst_agent_run_turn_ex(a, "run echo mcheck", &hooks, err, sizeof(err));
      CHECK(g_wp6_exit == 0 && strstr(g_wp6_out, "mcheck") != NULL &&
                g_wp6_perm_calls == 0 &&
                rt_json_int(rt, "mutations") == m0,
            "whitelisted shell increments neither mutations nor asks permission");
      cst_agent_destroy(a);
    }
  }

  /* 4. read_only_shell non-whitelist refused even with YOLO + auto_approve. */
  run_wp6_tool_turn(root, api_base, "robad_redir", "run_shell",
                    "{\"cmd\":\"echo hi > wp6_ro_escape.txt\"}", 0, 1, 1, 1, NULL);
  CHECK(g_wp6_exit != 0 && strstr(g_wp6_out, "read-only shell mode") != NULL,
        "non-whitelisted write redirect refused despite YOLO");
  snprintf(p, sizeof(p), "%s/wp6_ro_escape.txt", root);
  CHECK(access(p, F_OK) != 0, "refused redirect created no file");

  run_wp6_tool_turn(root, api_base, "robad_make", "run_shell",
                    "{\"cmd\":\"make -n\"}", 0, 1, 1, 1, NULL);
  CHECK(g_wp6_exit != 0 && strstr(g_wp6_out, "read-only shell mode") != NULL,
        "non-whitelisted build command make -n refused despite YOLO");

  atomic_store(&g_mode, 2);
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
  test_wp4_denied_cancel_and_evidence(root, api_base);
  test_wp5_scoped_shell_sandbox(root, api_base);
  test_wp6_permissions_and_read_only_shell(root, api_base);

  test_rmrf(root);
  if (nfail) {
    fprintf(stderr, "%d failure(s)\n", nfail);
    return 1;
  }
  puts("test_loop_guards: OK");
  return 0;
}
