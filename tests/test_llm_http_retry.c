/* End-to-end HTTP retry pacing against a local loopback mock server:
 * - 429 budget is independent and never falls through to generic retries.
 * - 429 retries do not consume the generic 5xx `attempt` counter.
 * - Fractional Retry-After ("0.2") on 503 is honoured and reported via on_wait.
 * - A stream cut after partial deltas is never resent.
 */
#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_agent.h"
#include "cst_models.h"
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

typedef struct {
  int status;            /* 200, 429, 503 */
  const char *retry_after; /* header value or NULL */
  int partial;           /* 200 with partial delta, no completion marker */
} step_t;

static test_sock_t g_lfd;
static step_t g_script[16];
static int g_nscript;
static int g_provider_proto; /* CST_PROTO_* */
static atomic_int g_req_count;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_reasons[64][32];
static long g_wait_ms[64];
static int g_nwaits;
static char g_text[16384];
static size_t g_text_len;

static void reset_observers(void) {
  pthread_mutex_lock(&g_mu);
  g_nwaits = 0;
  g_text_len = 0;
  g_text[0] = 0;
  pthread_mutex_unlock(&g_mu);
}

static void on_wait_cb(const char *reason, long wait_ms, void *ud) {
  (void)ud;
  pthread_mutex_lock(&g_mu);
  if (g_nwaits < 64) {
    snprintf(g_reasons[g_nwaits], sizeof(g_reasons[g_nwaits]), "%s",
             reason ? reason : "");
    g_wait_ms[g_nwaits] = wait_ms;
    g_nwaits++;
  }
  pthread_mutex_unlock(&g_mu);
}

static void on_delta_cb(const char *d, size_t n, void *ud) {
  (void)ud;
  pthread_mutex_lock(&g_mu);
  if (d && g_text_len + n < sizeof(g_text)) {
    memcpy(g_text + g_text_len, d, n);
    g_text_len += n;
    g_text[g_text_len] = 0;
  }
  pthread_mutex_unlock(&g_mu);
}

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

static const char *ok_body(int proto, int partial) {
  if (proto == CST_PROTO_ANTHROPIC_MESSAGES) {
    if (partial)
      return "event: content_block_delta\n"
             "data: {\"type\":\"content_block_delta\",\"index\":0,"
             "\"delta\":{\"type\":\"text_delta\",\"text\":\"PARTIAL\"}}\n\n";
    return "event: message_start\n"
           "data: {\"type\":\"message_start\",\"message\":{\"id\":\"m1\","
           "\"type\":\"message\",\"role\":\"assistant\",\"content\":[],"
           "\"usage\":{\"input_tokens\":5,\"output_tokens\":0}}}\n\n"
           "event: content_block_start\n"
           "data: {\"type\":\"content_block_start\",\"index\":0,"
           "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
           "event: content_block_delta\n"
           "data: {\"type\":\"content_block_delta\",\"index\":0,"
           "\"delta\":{\"type\":\"text_delta\",\"text\":\"OK-ANSWER\"}}\n\n"
           "event: content_block_stop\n"
           "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
           "event: message_delta\n"
           "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":"
           "\"end_turn\"},\"usage\":{\"output_tokens\":4}}\n\n"
           "event: message_stop\n"
           "data: {\"type\":\"message_stop\"}\n\n";
  }
  if (proto == CST_PROTO_GEMINI_NATIVE) {
    if (partial)
      return "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{"
             "\"text\":\"PARTIAL\"}]}}]}\n\n";
    return "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{"
           "\"text\":\"OK-ANSWER\"}]},\"finishReason\":\"STOP\"}]}\n\n";
  }
  if (partial)
    return "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"PARTIAL\"},"
           "\"finish_reason\":null}]}\n\n";
  return "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"OK-ANSWER\"},"
         "\"finish_reason\":null}]}\n\n"
         "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
         "\"stop\"}]}\n\n"
         "data: [DONE]\n\n";
}

static void handle_conn(test_sock_t fd) {
#ifdef _WIN32
  unsigned long tv = 5000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
#else
  struct timeval tv = {5, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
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
  int idx = atomic_fetch_add(&g_req_count, 1);
  step_t st = {200, NULL, 0};
  if (idx < g_nscript)
    st = g_script[idx];
  const char *body =
      st.status == 200 ? ok_body(g_provider_proto, st.partial) : "{\"error\":{"
      "\"message\":\"mock rejection\",\"type\":\"mock_error\"}}";
  size_t blen = strlen(body);
  char hdr[512];
  int hl = snprintf(hdr, sizeof(hdr),
                    "HTTP/1.1 %d Mock\r\nContent-Type: text/event-stream\r\n"
                    "Connection: close\r\nContent-Length: %zu\r\n",
                    st.status, blen);
  if (hl > 0)
    send_all(fd, hdr, (size_t)hl);
  if (st.retry_after) {
    char ra[256];
    int rl = snprintf(ra, sizeof(ra), "Retry-After: %s\r\n", st.retry_after);
    if (rl > 0)
      send_all(fd, ra, (size_t)rl);
  }
  send_all(fd, "\r\n", 2);
  send_all(fd, body, blen);
  test_sock_close(fd);
  cst_buf_free(&req);
}

static void *server_main(void *p) {
  (void)p;
  for (;;) {
    test_sock_t fd = accept(g_lfd, NULL, NULL);
    if (fd == TEST_BAD_SOCK)
      return NULL;
    handle_conn(fd);
  }
  return NULL;
}

static void set_script(const step_t *steps, int n) {
  /* Server handles connections sequentially and closes each before the next
   * request arrives; clear any prior in-flight socket before resetting. */
  memcpy(g_script, steps, (size_t)n * sizeof(step_t));
  g_nscript = n;
  atomic_store(&g_req_count, 0);
  reset_observers();
}

static void run_one_scenario(int proto, const char *api_base,
                             const char *retry_429, const step_t *steps,
                             int nsteps, int want_rc, int want_reqs,
                             int want_ra_200, const char *name) {
  setenv("HERMIT_RETRY_429", retry_429, 1);
  /* Protocol builds pick the endpoint; proto_style drives dispatch. */
  g_provider_proto = proto;
  set_script(steps, nsteps);

  cst_message_t m;
  memset(&m, 0, sizeof(m));
  m.role = CST_ROLE_USER;
  m.content = "hi";

  cst_llm_stats_t stats;
  memset(&stats, 0, sizeof(stats));
  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.api_base = api_base;
  r.api_key = "test-key";
  r.model = "mock-model";
  r.proto_style = proto;
  r.msgs = &m;
  r.nmsgs = 1;
  r.stats = &stats;
  r.on_delta = on_delta_cb;
  r.on_wait = on_wait_cb;

  double t0 = os_now_ms();
  char err[512];
  int rc = cst_llm_chat_stream(&r, err, sizeof(err));
  double elapsed = os_now_ms() - t0;

  CHECK(rc == want_rc, name);
  CHECK(atomic_load(&g_req_count) == want_reqs, "request count exact");
  if (rc != 0)
    fprintf(stderr, "  [%s] rc=%d req=%d err=%s\n", name, rc,
            atomic_load(&g_req_count), err);
  if (want_rc == 0 && steps[nsteps - 1].status == 200 &&
      !steps[nsteps - 1].partial) {
    pthread_mutex_lock(&g_mu);
    int has_ok = strstr(g_text, "OK-ANSWER") != NULL;
    pthread_mutex_unlock(&g_mu);
    CHECK(has_ok, "completed stream delivered OK-ANSWER delta");
  }
  if (want_ra_200) {
    pthread_mutex_lock(&g_mu);
    int found = 0;
    for (int i = 0; i < g_nwaits; i++)
      if (strcmp(g_reasons[i], "retry-after") == 0 && g_wait_ms[i] == 200)
        found = 1;
    pthread_mutex_unlock(&g_mu);
    CHECK(found || elapsed >= 180, "Retry-After 0.2 honoured via on_wait/timing");
  }
}

static void run_matrix(const char *api_base, int proto) {
  {
    /* 1. 429 exhausts only n429 (2), never falls into generic retries. */
    const step_t s[] = {{429, "0", 0}, {429, "0", 0}, {429, "0", 0}, {200, NULL, 0}};
    run_one_scenario(proto, api_base, "2", s, 4, -1, 3, 0,
                     "429 budget independent");
  }
  {
    /* 2. 429s do not burn attempt: 2x429 + 2x503 still reaches 5th OK. */
    const step_t s[] = {{429, "0", 0}, {429, "0", 0}, {503, "0", 0},
                        {503, "0", 0}, {200, NULL, 0}};
    run_one_scenario(proto, api_base, "2", s, 5, 0, 5, 0,
                     "429 does not consume attempt");
  }
  {
    /* 3. Fractional Retry-After on 503. */
    const step_t s[] = {{503, "0.2", 0}, {200, NULL, 0}};
    run_one_scenario(proto, api_base, "2", s, 2, 0, 2, 1,
                     "503 fractional Retry-After");
  }
  {
    /* 4. Partial output cut is never resent. */
    const step_t s[] = {{200, NULL, 1}, {200, NULL, 0}};
    run_one_scenario(proto, api_base, "2", s, 2, -1, 1, 0,
                     "partial stream not resent");
  }
  unsetenv("HERMIT_RETRY_429");
}

int main(void) {
  test_sock_init();
  curl_global_init(CURL_GLOBAL_DEFAULT);
  unsetenv("HERMIT_TPM");
  unsetenv("CST_TPM");
  unsetenv("HERMIT_REPLAY_SSE");
  unsetenv("CST_REPLAY_SSE");

  g_lfd = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(g_lfd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  socklen_t al = sizeof(addr);
  if (bind(g_lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
      listen(g_lfd, 16) != 0 ||
      getsockname(g_lfd, (struct sockaddr *)&addr, &al) != 0) {
    perror("bind/listen");
    return 1;
  }
  unsigned port = (unsigned)ntohs(addr.sin_port);
  char base_v1[128], base_root[128];
  snprintf(base_v1, sizeof(base_v1), "http://127.0.0.1:%u/v1", port);
  snprintf(base_root, sizeof(base_root), "http://127.0.0.1:%u", port);

  pthread_t srv;
  if (pthread_create(&srv, NULL, server_main, NULL) != 0)
    return 1;

  run_matrix(base_v1, CST_PROTO_OPENAI_COMPAT);
  run_matrix(base_v1, CST_PROTO_ANTHROPIC_MESSAGES);
  run_matrix(base_root, CST_PROTO_GEMINI_NATIVE);

  unsetenv("HERMIT_RETRY_429");
  /* Note: mock server thread is blocked in accept() for the remaining process
   * lifetime, just like test_loop_guards.c; process exit reaps it. */
  test_sock_close(g_lfd);
  if (nfail) {
    fprintf(stderr, "test_llm_http_retry: %d failed\n", nfail);
    return 1;
  }
  printf("test_llm_http_retry: OK\n");
  return 0;
}
