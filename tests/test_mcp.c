/* MCP client: the test binary doubles as a stdio MCP server (--server).
 * Covers the handshake, paginated tools/list, registration, tools/call
 * content mapping, isError, server->client requests, stdout noise,
 * cancellation, a crashing server and bad configs. Also spins a fake
 * Streamable HTTP MCP on loopback (Bearer + headers + session id). */
#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_attach.h"
#include "cst_mcp.h"
#include "cst_tools.h"
#include "cst_util.h"
#include "os_compat.h"

#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#define CST_TEST_SOCKETS
#include "cst_test_util.h"

static int nfail;
static char g_tmp[OS_PATH_MAX];
static cst_agent_t *g_agent;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

/* ---------- fake server ---------- */

static void reply(const cJSON *id, cJSON *result) {
  cJSON *m = cJSON_CreateObject();
  cJSON_AddStringToObject(m, "jsonrpc", "2.0");
  cJSON_AddItemToObject(m, "id", cJSON_Duplicate(id, 1));
  cJSON_AddItemToObject(m, "result", result);
  char *s = cJSON_PrintUnformatted(m);
  printf("%s\n", s);
  fflush(stdout);
  free(s);
  cJSON_Delete(m);
}

static cJSON *tool(const char *name, const char *desc) {
  cJSON *t = cJSON_CreateObject();
  cJSON_AddStringToObject(t, "name", name);
  cJSON_AddStringToObject(t, "description", desc);
  cJSON *s = cJSON_AddObjectToObject(t, "inputSchema");
  cJSON_AddStringToObject(s, "type", "object");
  cJSON *p = cJSON_AddObjectToObject(s, "properties");
  cJSON *n = cJSON_AddObjectToObject(p, "n");
  cJSON_AddStringToObject(n, "type", "integer");
  cJSON *x = cJSON_AddObjectToObject(p, "text");
  cJSON_AddStringToObject(x, "type", "string");
  return t;
}

static cJSON *text_result(const char *text, int is_error) {
  cJSON *r = cJSON_CreateObject();
  cJSON *c = cJSON_AddArrayToObject(r, "content");
  cJSON *it = cJSON_CreateObject();
  cJSON_AddStringToObject(it, "type", "text");
  cJSON_AddStringToObject(it, "text", text);
  cJSON_AddItemToArray(c, it);
  if (is_error)
    cJSON_AddTrueToObject(r, "isError");
  return r;
}

static int server(void) {
  fprintf(stderr, "fake server starting\n");
  printf("this line is not JSON-RPC\n");
  fflush(stdout);
  char line[65536];
  while (fgets(line, sizeof(line), stdin)) {
    cJSON *m = cJSON_Parse(line);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(m, "id");
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(m, "method");
    const char *mt = cJSON_IsString(method) ? method->valuestring : "";
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(m, "params");
    if (strcmp(mt, "initialize") == 0) {
      cJSON *r = cJSON_CreateObject();
      cJSON_AddStringToObject(r, "protocolVersion", "2025-06-18");
      cJSON_AddObjectToObject(cJSON_AddObjectToObject(r, "capabilities"),
                              "tools");
      cJSON *si = cJSON_AddObjectToObject(r, "serverInfo");
      cJSON_AddStringToObject(si, "name", "fake");
      reply(id, r);
    } else if (strcmp(mt, "tools/list") == 0) {
      const cJSON *cur = cJSON_GetObjectItemCaseSensitive(params, "cursor");
      cJSON *r = cJSON_CreateObject();
      cJSON *tools = cJSON_AddArrayToObject(r, "tools");
      if (!cur) {
        cJSON_AddItemToArray(tools, tool("echo", "Echo the arguments."));
        cJSON *ot = tool("odd.name/x", "Sanitized name.");
        cJSON *ann = cJSON_AddObjectToObject(ot, "annotations");
        cJSON_AddBoolToObject(ann, "readOnlyHint", 1);
        cJSON_AddItemToArray(tools, ot);
        cJSON_AddStringToObject(r, "nextCursor", "page2");
      } else {
        cJSON_AddItemToArray(tools, tool("fail", "Always fails."));
        cJSON_AddItemToArray(tools, tool("mixed", "Mixed content."));
        cJSON_AddItemToArray(tools, tool("hang", "Never answers."));
        cJSON_AddItemToArray(tools, tool("crash", "Exits."));
        cJSON_AddItemToArray(tools, tool("pic", "Returns images."));
      }
      reply(id, r);
    } else if (strcmp(mt, "tools/call") == 0) {
      const char *name = cJSON_GetObjectItemCaseSensitive(params, "name")
                             ->valuestring;
      const char *logp = getenv("FAKE_CALL_LOG");
      if (logp && *logp) {
        FILE *lf = fopen(logp, "a");
        if (lf) {
          fprintf(lf, "%s\n", name);
          fclose(lf);
        }
      }
      const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
      if (strcmp(name, "echo") == 0) {
        /* a server->client request first; the client must answer it */
        printf("{\"jsonrpc\":\"2.0\",\"id\":\"s1\",\"method\":\"ping\"}\n");
        fflush(stdout);
        char pong[4096];
        int ok = fgets(pong, sizeof(pong), stdin) && strstr(pong, "\"s1\"") &&
                 strstr(pong, "\"result\"");
        char *a = cJSON_PrintUnformatted(args);
        char out[8192];
        const char *env = getenv("FAKE_ENV");
        snprintf(out, sizeof(out), "args=%s ping=%s env=%s", a,
                 ok ? "ok" : "missing", env ? env : "");
        free(a);
        reply(id, text_result(out, 0));
      } else if (strcmp(name, "fail") == 0) {
        reply(id, text_result("bad input", 1));
      } else if (strcmp(name, "mixed") == 0) {
        cJSON *r = text_result("first", 0);
        cJSON *c = cJSON_GetObjectItemCaseSensitive(r, "content");
        cJSON *img = cJSON_CreateObject();
        cJSON_AddStringToObject(img, "type", "image");
        cJSON_AddStringToObject(img, "mimeType", "image/png");
        cJSON_AddStringToObject(img, "data", "AAAA");
        cJSON_AddItemToArray(c, img);
        cJSON *res = cJSON_CreateObject();
        cJSON_AddStringToObject(res, "type", "resource");
        cJSON *rr = cJSON_AddObjectToObject(res, "resource");
        cJSON_AddStringToObject(rr, "uri", "file:///x");
        cJSON_AddStringToObject(rr, "text", "resource text");
        cJSON_AddItemToArray(c, res);
        reply(id, r);
      } else if (strcmp(name, "pic") == 0) {
        cJSON *r = text_result("a chart", 0);
        cJSON *c = cJSON_GetObjectItemCaseSensitive(r, "content");
        const char *datas[] = {
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAC"
            "hwGA60e6kgAAAABJRU5ErkJggg==",
            "AAAA"};
        for (int i = 0; i < 2; i++) {
          cJSON *img = cJSON_CreateObject();
          cJSON_AddStringToObject(img, "type", "image");
          cJSON_AddStringToObject(img, "mimeType", "image/png");
          cJSON_AddStringToObject(img, "data", datas[i]);
          cJSON_AddItemToArray(c, img);
        }
        reply(id, r);
      } else if (strcmp(name, "crash") == 0) {
        fprintf(stderr, "fatal: fake crash\n");
        exit(3);
      }
      /* hang: no reply */
    }
    cJSON_Delete(m);
  }
  return 0;
}

/* ---------- fake Streamable HTTP MCP ---------- */

static test_sock_t g_http_listen = TEST_BAD_SOCK;
static volatile int g_http_stop;
static int g_http_port;
static int g_http_got_session;
static int g_http_got_proto;
static int g_http_got_custom;
static int g_http_calls;
static char g_http_last_auth[128];

static void http_send(test_sock_t c, int status, const char *extra_hdr,
                      const char *ctype, const char *body) {
  char hdr[1024];
  int n = snprintf(hdr, sizeof(hdr),
                   "HTTP/1.1 %d OK\r\nContent-Type: %s\r\n"
                   "Content-Length: %zu\r\nConnection: close\r\n%s\r\n",
                   status, ctype, body ? strlen(body) : 0,
                   extra_hdr ? extra_hdr : "");
  send(c, hdr, n, 0);
  if (body && body[0])
    send(c, body, (int)strlen(body), 0);
}

static void http_send_202(test_sock_t c) {
  const char *hdr = "HTTP/1.1 202 Accepted\r\nContent-Length: 0\r\n"
                    "Connection: close\r\n\r\n";
  send(c, hdr, (int)strlen(hdr), 0);
}

static char *http_read_req(test_sock_t c, size_t *body_off, size_t *body_len) {
  size_t cap = 8192, len = 0;
  char *b = malloc(cap);
  char tmp[4096];
  *body_off = 0;
  *body_len = 0;
  if (!b)
    return NULL;
  for (;;) {
    long n = recv(c, tmp, sizeof(tmp), 0);
    if (n <= 0)
      break;
    if (len + (size_t)n + 1 > cap) {
      cap *= 2;
      char *nb = realloc(b, cap);
      if (!nb) {
        free(b);
        return NULL;
      }
      b = nb;
    }
    memcpy(b + len, tmp, (size_t)n);
    len += (size_t)n;
    b[len] = 0;
    char *sep = strstr(b, "\r\n\r\n");
    if (!sep)
      continue;
    *body_off = (size_t)(sep - b) + 4;
    const char *cl = strstr(b, "Content-Length:");
    if (!cl)
      cl = strstr(b, "content-length:");
    size_t want = 0;
    if (cl)
      want = (size_t)atoi(cl + 15);
    if (len >= *body_off + want) {
      *body_len = want;
      return b;
    }
  }
  free(b);
  return NULL;
}

static void *http_serve(void *arg) {
  (void)arg;
  while (!g_http_stop) {
    struct timeval tv = {0, 200000};
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(g_http_listen, &rfds);
    if (select((int)g_http_listen + 1, &rfds, NULL, NULL, &tv) <= 0)
      continue;
    test_sock_t c = accept(g_http_listen, NULL, NULL);
    if (c == TEST_BAD_SOCK)
      continue;
    size_t off = 0, blen = 0;
    char *req = http_read_req(c, &off, &blen);
    if (!req) {
      test_sock_close(c);
      continue;
    }
    g_http_calls++;
    if (strstr(req, "Authorization: Bearer test-token"))
      snprintf(g_http_last_auth, sizeof(g_http_last_auth), "ok");
    else
      g_http_last_auth[0] = 0;
    if (strstr(req, "X-Test-Header: yes"))
      g_http_got_custom = 1;
    if (strstr(req, "MCP-Protocol-Version:"))
      g_http_got_proto = 1;
    if (strstr(req, "Mcp-Session-Id: sess-http-1"))
      g_http_got_session = 1;

    int is_delete = strncmp(req, "DELETE ", 7) == 0;
    const char *body = req + off;
    cJSON *msg = blen ? cJSON_ParseWithLength(body, blen) : NULL;
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(msg, "method");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(msg, "id");
    const char *mt = cJSON_IsString(method) ? method->valuestring : "";

    if (!g_http_last_auth[0] && !is_delete) {
      http_send(c, 401, NULL, "application/json",
                "{\"error\":\"unauthorized\"}");
    } else if (is_delete) {
      http_send_202(c);
    } else if (strcmp(mt, "initialize") == 0) {
      cJSON *r = cJSON_CreateObject();
      cJSON_AddStringToObject(r, "jsonrpc", "2.0");
      cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
      cJSON *res = cJSON_AddObjectToObject(r, "result");
      cJSON_AddStringToObject(res, "protocolVersion", "2025-06-18");
      cJSON_AddObjectToObject(res, "capabilities");
      cJSON *si = cJSON_AddObjectToObject(res, "serverInfo");
      cJSON_AddStringToObject(si, "name", "fake-http");
      char *s = cJSON_PrintUnformatted(r);
      http_send(c, 200, "Mcp-Session-Id: sess-http-1\r\n",
                "application/json", s);
      free(s);
      cJSON_Delete(r);
    } else if (strcmp(mt, "notifications/initialized") == 0 ||
               strcmp(mt, "notifications/cancelled") == 0 || !id) {
      http_send_202(c);
    } else if (strcmp(mt, "tools/list") == 0) {
      /* SSE response with one tool */
      const char *sse =
          "event: message\r\n"
          "data: {\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"tools\":[{"
          "\"name\":\"echo\",\"description\":\"HTTP echo\","
          "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
          "\"n\":{\"type\":\"integer\"}}}}]}}\r\n\r\n";
      /* id in SSE must match the request id */
      cJSON *wrap = cJSON_CreateObject();
      cJSON_AddStringToObject(wrap, "jsonrpc", "2.0");
      cJSON_AddItemToObject(wrap, "id", cJSON_Duplicate(id, 1));
      cJSON *res = cJSON_AddObjectToObject(wrap, "result");
      cJSON *tools = cJSON_AddArrayToObject(res, "tools");
      cJSON *t = cJSON_CreateObject();
      cJSON_AddStringToObject(t, "name", "echo");
      cJSON_AddStringToObject(t, "description", "HTTP echo");
      cJSON *sch = cJSON_AddObjectToObject(t, "inputSchema");
      cJSON_AddStringToObject(sch, "type", "object");
      cJSON *props = cJSON_AddObjectToObject(sch, "properties");
      cJSON *np = cJSON_AddObjectToObject(props, "n");
      cJSON_AddStringToObject(np, "type", "integer");
      cJSON_AddItemToArray(tools, t);
      char *js = cJSON_PrintUnformatted(wrap);
      char ssebuf[4096];
      snprintf(ssebuf, sizeof(ssebuf),
               "event: message\ndata: %s\n\n", js);
      free(js);
      cJSON_Delete(wrap);
      http_send(c, 200, NULL, "text/event-stream", ssebuf);
      (void)sse;
    } else if (strcmp(mt, "tools/call") == 0) {
      const cJSON *params = cJSON_GetObjectItemCaseSensitive(msg, "params");
      const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
      char *a = cJSON_PrintUnformatted(args);
      char text[512];
      snprintf(text, sizeof(text), "http-args=%s", a ? a : "{}");
      free(a);
      cJSON *r = cJSON_CreateObject();
      cJSON_AddStringToObject(r, "jsonrpc", "2.0");
      cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
      cJSON *res = cJSON_AddObjectToObject(r, "result");
      cJSON *content = cJSON_AddArrayToObject(res, "content");
      cJSON *it = cJSON_CreateObject();
      cJSON_AddStringToObject(it, "type", "text");
      cJSON_AddStringToObject(it, "text", text);
      cJSON_AddItemToArray(content, it);
      char *s = cJSON_PrintUnformatted(r);
      http_send(c, 200, NULL, "application/json", s);
      free(s);
      cJSON_Delete(r);
    } else {
      http_send(c, 400, NULL, "application/json", "{\"error\":\"bad\"}");
    }
    cJSON_Delete(msg);
    free(req);
    test_sock_close(c);
  }
  return NULL;
}

static int http_start(void) {
  test_sock_init();
  g_http_listen = socket(AF_INET, SOCK_STREAM, 0);
  if (g_http_listen == TEST_BAD_SOCK)
    return -1;
#ifndef _WIN32
  int one = 1;
  setsockopt(g_http_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(g_http_listen, (struct sockaddr *)&a, sizeof(a)) != 0)
    return -1;
  if (listen(g_http_listen, 8) != 0)
    return -1;
  socklen_t al = sizeof(a);
  if (getsockname(g_http_listen, (struct sockaddr *)&a, &al) != 0)
    return -1;
  g_http_port = ntohs(a.sin_port);
  g_http_stop = 0;
  return 0;
}

static int call(const char *tool, const char *k, const char *v,
                cst_tool_result_t *r) {
  ctl_tool_call_t c;
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "%s", tool);
  if (k) {
    snprintf(c.args[0].key, sizeof(c.args[0].key), "%s", k);
    c.args[0].value = (char *)v;
    c.args[0].value_len = strlen(v);
    c.nargs = 1;
  }
  cst_tool_ctx_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.workspace_root = g_tmp;
  ctx.agent = g_agent;
  memset(r, 0, sizeof(*r));
  return cst_tool_run(&ctx, &c, r);
}

static const cst_mcp_info_t *info_of(const char *name, cst_mcp_info_t *buf,
                                     int n) {
  for (int i = 0; i < n; i++)
    if (strcmp(buf[i].name, name) == 0)
      return &buf[i];
  return NULL;
}

static int g_mcp_perm_calls;
static char g_mcp_perm_tool[128];
static char g_mcp_tool_out[8192];
static int g_mcp_tool_exit;

static int mcp_perm_cb(const char *name, const char *detail,
                       const char *preview, void *ud) {
  (void)detail; (void)preview; (void)ud;
  g_mcp_perm_calls++;
  snprintf(g_mcp_perm_tool, sizeof(g_mcp_perm_tool), "%s", name ? name : "");
  return CST_PERM_DENY;
}
static void mcp_tool_result_cb(const ctl_tool_call_t *c, const char *out,
                               size_t n, int exit_code, void *ud) {
  (void)c; (void)ud;
  size_t k = n < sizeof(g_mcp_tool_out) - 1 ? n : sizeof(g_mcp_tool_out) - 1;
  if (out && k)
    memcpy(g_mcp_tool_out, out, k);
  g_mcp_tool_out[k] = 0;
  g_mcp_tool_exit = exit_code;
}
static int count_log_name(const char *log_path, const char *name) {
  FILE *f = fopen(log_path, "r");
  if (!f)
    return 0;
  int count = 0;
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
      line[--n] = 0;
    if (strcmp(line, name) == 0)
      count++;
  }
  fclose(f);
  return count;
}
static void write_text_file(const char *path, const char *body) {
  FILE *f = fopen(path, "wb");
  CHECK(f != NULL, "write replay fixture");
  if (f) {
    fputs(body, f);
    fclose(f);
  }
}
static void write_tool_replay(const char *path, const char *name,
                              const char *args) {
  cJSON *s1 = cJSON_CreateString(name);
  cJSON *s2 = cJSON_CreateString(args);
  char *q1 = cJSON_PrintUnformatted(s1);
  char *q2 = cJSON_PrintUnformatted(s2);
  cst_buf_t b = {0};
  cst_buf_printf(&b,
                 "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":"
                 "[{\"index\":0,\"id\":\"call_mcp\",\"type\":\"function\","
                 "\"function\":{\"name\":%s,\"arguments\":%s}}]},"
                 "\"finish_reason\":null}]}\n\n"
                 "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                 "\"finish_reason\":\"tool_calls\"}]}\n\n"
                 "data: [DONE]\n\n",
                 q1, q2);
  write_text_file(path, b.buf ? b.buf : "");
  cst_buf_free(&b);
  free(q1);
  free(q2);
  cJSON_Delete(s1);
  cJSON_Delete(s2);
}

static void test_wp6_mcp_perm_behavior(void) {
  const char *echo_name = "mcp__fake__echo";
  const char *fail_name = "mcp__fake__fail";
  const char *odd_name = "mcp__fake__odd_name_x";
  const cst_tool_def_t *ed = cst_tool_find(echo_name);
  const cst_tool_def_t *od = cst_tool_find(odd_name);
  CHECK(ed && od, "MCP tools registered for behavior tests");
  if (!ed || !od)
    return;

  cst_agent_config_t acfg;
  memset(&acfg, 0, sizeof(acfg));
  acfg.read_only = 1;
  CHECK(!cst_tool_active(&acfg, ed), "read_only rejects WRITE MCP echo tool");
  CHECK(cst_tool_active(&acfg, od), "read_only keeps readOnlyHint odd_name_x active");

  char rdir[OS_PATH_MAX + 64], fpath[OS_PATH_MAX + 96], logp[OS_PATH_MAX + 64];
  snprintf(rdir, sizeof(rdir), "%s/mcp_replay", g_tmp);
  os_mkdir_p(rdir, 0755);
  snprintf(logp, sizeof(logp), "%s/mcp_calls.log", g_tmp);

  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", g_tmp);
  snprintf(cfg.api_base, sizeof(cfg.api_base), "http://replay/v1");
  snprintf(cfg.model, sizeof(cfg.model), "deepseek-flash");
  snprintf(cfg.provider, sizeof(cfg.provider), "deepseek");
  cfg.protocol = CST_PROTO_NATIVE_EOS;
  cfg.max_steps = 5;
  cfg.headless = 1;
  cfg.approval = CST_APPROVAL_ASK;
  cfg.confirm_write = 1;
  cfg.confirm_net = 0; /* echo is WRITE: only confirm_write may prompt for it */

  setenv("CST_REPLAY_SSE", rdir, 1);
  setenv("CST_IDLE_RETRIES", "0", 1);

  /* 1. autoApprove echo runs with confirm_write=1 and ZERO on_permission calls. */
  snprintf(fpath, sizeof(fpath), "%s/0000.sse", rdir);
  write_tool_replay(fpath, echo_name, "{\"n\":77}");
  snprintf(fpath, sizeof(fpath), "%s/0001.sse", rdir);
  write_text_file(fpath,
                  "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                  "\"mcp-echo-ok\"},\"finish_reason\":null}]}\n\n"
                  "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                  "\"finish_reason\":\"stop\"}]}\n\n"
                  "data: [DONE]\n\n");

  snprintf(cfg.session_path, sizeof(cfg.session_path), "%.3800s/mcp_a1.jsonl", g_tmp);
  cst_llm_trace_reset();
  cst_agent_t *a = cst_agent_create(&cfg);
  CHECK(a != NULL, "agent for autoApprove MCP echo");
  if (a) {
    g_mcp_perm_calls = 0;
    g_mcp_tool_exit = -1;
    g_mcp_tool_out[0] = 0;
    cst_agent_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.on_permission = mcp_perm_cb;
    hooks.on_tool_result = mcp_tool_result_cb;
    char err[512] = {0};
    int rc = cst_agent_run_turn_ex(a, "call echo", &hooks, err, sizeof(err));
    CHECK(rc == 0 && g_mcp_tool_exit == 0 &&
              strstr(g_mcp_tool_out, "args={\"n\":77}") != NULL &&
              g_mcp_perm_calls == 0,
          "autoApprove MCP WRITE executes under confirm_write without prompt");
    cst_agent_destroy(a);
  }

  /* 2. Non-autoApprove fail asks via confirm_write (not confirm_net=0). */
  snprintf(fpath, sizeof(fpath), "%s/0000.sse", rdir);
  write_tool_replay(fpath, fail_name, "{}");
  cst_llm_trace_reset();
  snprintf(cfg.session_path, sizeof(cfg.session_path), "%.3800s/mcp_a2.jsonl", g_tmp);
  a = cst_agent_create(&cfg);
  CHECK(a != NULL, "agent for confirm_write MCP fail");
  if (a) {
    g_mcp_perm_calls = 0;
    g_mcp_perm_tool[0] = 0;
    g_mcp_tool_exit = -1;
    cst_agent_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.on_permission = mcp_perm_cb;
    hooks.on_tool_result = mcp_tool_result_cb;
    char err[512] = {0};
    cst_agent_run_turn_ex(a, "call fail", &hooks, err, sizeof(err));
    CHECK(g_mcp_perm_calls == 1 && strcmp(g_mcp_perm_tool, fail_name) == 0 &&
              g_mcp_tool_exit != 0,
          "non-autoApprove WRITE MCP asks on confirm_write and honors deny");
    cst_agent_destroy(a);
  }

  /* 3. Plan mode refuses mcp__fake__echo before server receives tools/call. */
  int echo_calls_before = count_log_name(logp, "echo");
  snprintf(fpath, sizeof(fpath), "%s/0000.sse", rdir);
  write_tool_replay(fpath, echo_name, "{\"n\":99}");
  cst_llm_trace_reset();
  cst_agent_config_t pcfg = cfg;
  pcfg.plan_mode = 1;
  snprintf(pcfg.session_path, sizeof(pcfg.session_path), "%.3800s/mcp_a3.jsonl", g_tmp);
  CHECK(cst_tool_active(&pcfg, ed), "plan_mode keeps tools[] schema active");
  a = cst_agent_create(&pcfg);
  CHECK(a != NULL, "agent for Plan mode MCP refusal");
  if (a) {
    g_mcp_perm_calls = 0;
    g_mcp_tool_exit = 0;
    g_mcp_tool_out[0] = 0;
    cst_agent_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.on_permission = mcp_perm_cb;
    hooks.on_tool_result = mcp_tool_result_cb;
    char err[512] = {0};
    int rc = cst_agent_run_turn_ex(a, "plan echo", &hooks, err, sizeof(err));
    CHECK(rc == 0 && g_mcp_tool_exit != 0 &&
              strstr(g_mcp_tool_out, "Plan mode is on") != NULL &&
              g_mcp_perm_calls == 0,
          "Plan mode refuses MCP WRITE with Plan mode error");
    cst_agent_destroy(a);
  }
  CHECK(count_log_name(logp, "echo") == echo_calls_before,
        "Plan mode refusal never sent tools/call to MCP server");

  unsetenv("CST_REPLAY_SSE");
  cst_llm_trace_reset();
  test_rmrf(rdir);
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--server") == 0)
    return server();

  curl_global_init(CURL_GLOBAL_DEFAULT);

  char self[OS_PATH_MAX];
  if (os_realpath(argv[0], self, sizeof(self)) != 0) {
    fprintf(stderr, "cannot resolve %s\n", argv[0]);
    return 1;
  }
  if (os_temp_dir(g_tmp, sizeof(g_tmp)) != 0)
    snprintf(g_tmp, sizeof(g_tmp), ".");
  setenv("CST_TEST_SECRET", "s3cret", 1);
  setenv("MCP_HTTP_TOKEN", "test-token", 1);

  CHECK(http_start() == 0, "http fake listen");
  pthread_t http_th;
  CHECK(pthread_create(&http_th, NULL, http_serve, NULL) == 0, "http thread");

  char cfg[OS_PATH_MAX + 128];
  snprintf(cfg, sizeof(cfg),
           "{\"command\": \"%s\", \"args\": [\"--server\"], "
           "\"env\": {\"FAKE_ENV\": \"v=${CST_TEST_SECRET}\"}, "
           "\"autoApprove\": [\"echo\"]}",
           self);
  CHECK(cst_mcp_add_config_json("fake", cfg, NULL, "user") == 0, "add fake");
  CHECK(cst_mcp_add_config_json("fake", cfg, NULL, "user") != 0,
        "duplicate name rejected");
  /* closed port: connection refused quickly (not a long DNS timeout) */
  CHECK(cst_mcp_add_config_json("remote",
                                "{\"url\": \"http://127.0.0.1:1/mcp\"}", NULL,
                                "user") == 0,
        "url server recorded");
  char http_cfg[512];
  snprintf(http_cfg, sizeof(http_cfg),
           "{\"url\": \"http://127.0.0.1:%d/mcp\", "
           "\"headers\": {\"Authorization\": \"Bearer ${MCP_HTTP_TOKEN}\", "
           "\"X-Test-Header\": \"yes\"}, \"autoApprove\": true}",
           g_http_port);
  CHECK(cst_mcp_add_config_json("httpfake", http_cfg, NULL, "user") == 0,
        "add http fake");
  CHECK(cst_mcp_add_config_json("ghost",
                                "{\"command\": \"/nonexistent/cst-mcp\"}",
                                NULL, "user") == 0,
        "ghost server recorded");
  CHECK(cst_mcp_add_config_json("off", "{\"command\": \"true\", "
                                       "\"disabled\": true}",
                                NULL, "user") == 0,
        "disabled server recorded");
  int ready = -1, total = -1;
  cst_mcp_counts(&ready, &total);
  CHECK(ready == 0 && total == 4, "counts before start (disabled excluded)");

  {
    char logp[OS_PATH_MAX + 64];
    snprintf(logp, sizeof(logp), "%s/mcp_calls.log", g_tmp);
    setenv("FAKE_CALL_LOG", logp, 1);
    remove(logp);
  }
  cst_mcp_start_all(g_tmp);
  cst_mcp_wait_ready(15000);

  cst_mcp_info_t mi[CST_MCP_MAX];
  int n = cst_mcp_info(mi, CST_MCP_MAX);
  const cst_mcp_info_t *f = info_of("fake", mi, n);
  CHECK(f && f->state == CST_MCP_READY && f->ntools == 7,
        "fake ready with 7 tools over two pages");
  const cst_mcp_info_t *rm = info_of("remote", mi, n);
  CHECK(rm && rm->state == CST_MCP_FAILED && rm->error[0],
        "unreachable url fails");
  const cst_mcp_info_t *hf = info_of("httpfake", mi, n);
  CHECK(hf && hf->state == CST_MCP_READY && hf->ntools == 1,
        "http fake ready with 1 tool");
  CHECK(hf && strstr(hf->command, "127.0.0.1"), "http info shows url");
  CHECK(g_http_got_custom, "custom header sent");
  CHECK(g_http_got_proto, "MCP-Protocol-Version after initialize");
  CHECK(g_http_got_session, "Mcp-Session-Id echoed on later requests");
  const cst_mcp_info_t *gh = info_of("ghost", mi, n);
  CHECK(gh && gh->state != CST_MCP_READY && gh->error[0],
        "missing command fails");
  const cst_mcp_info_t *of = info_of("off", mi, n);
  CHECK(of && of->state == CST_MCP_OFF, "disabled stays off");
  cst_mcp_counts(&ready, &total);
  CHECK(ready == 2 && total == 4, "counts after start");

  const cst_tool_def_t *hd = cst_tool_find("mcp__httpfake__echo");
  CHECK(hd && hd->perm == CST_TP_WRITE && hd->auto_approve == 1,
        "http tool autoApprove -> WRITE perm + auto_approve flag");
  cst_tool_result_t hr;
  call("mcp__httpfake__echo", "n", "7", &hr);
  CHECK(hr.exit_code == 0 && hr.out && strstr(hr.out, "http-args={\"n\":7}"),
        "http tools/call");
  cst_tool_result_free(&hr);

  const cst_tool_def_t *d = cst_tool_find("mcp__fake__echo");
  CHECK(d && d->perm == CST_TP_WRITE && d->auto_approve == 1 && d->schema_json &&
            strstr(d->schema_json, "\"integer\""),
        "echo registered: autoApprove keeps WRITE perm, sets auto_approve, schema kept");
  d = cst_tool_find("mcp__fake__fail");
  CHECK(d && d->perm == CST_TP_WRITE && d->auto_approve == 0,
        "fail (not autoApprove, no readOnlyHint) -> WRITE and not auto_approve");
  const cst_tool_def_t *od = cst_tool_find("mcp__fake__odd_name_x");
  CHECK(od != NULL, "tool name sanitized");
  CHECK(od && od->perm == CST_TP_READ && od->auto_approve == 0,
        "odd.name/x readOnlyHint:true -> READ and not auto_approve");

  cst_tool_result_t r;
  call("mcp__fake__echo", "n", "42", &r);
  CHECK(r.exit_code == 0 && r.out && strstr(r.out, "args={\"n\":42}"),
        "typed arguments");
  CHECK(r.out && strstr(r.out, "ping=ok"), "server ping answered");
  CHECK(r.out && strstr(r.out, "env=v=s3cret"), "env with ${VAR} expansion");
  cst_tool_result_free(&r);

  call("mcp__fake__fail", NULL, NULL, &r);
  CHECK(r.exit_code == 1 && r.out && strstr(r.out, "bad input"),
        "isError -> exit 1");
  cst_tool_result_free(&r);

  call("mcp__fake__mixed", NULL, NULL, &r);
  CHECK(r.exit_code == 0 && r.out && strstr(r.out, "first\n[image image/png") &&
            strstr(r.out, "resource text"),
        "content items mapped to text");
  CHECK(r.nattach == 0, "no session: images stay text");
  cst_tool_result_free(&r);

  cst_agent_config_t acfg;
  memset(&acfg, 0, sizeof(acfg));
  snprintf(acfg.workspace_root, sizeof(acfg.workspace_root), "%s", g_tmp);
  char sdir[1024];
  snprintf(sdir, sizeof(sdir), "%.900s/cst-mcp-test-%d", g_tmp, (int)getpid());
  os_mkdir_p(sdir, 0755);
  snprintf(acfg.session_path, sizeof(acfg.session_path), "%s/s.jsonl", sdir);
  g_agent = cst_agent_create(&acfg);
  CHECK(g_agent != NULL, "agent for the session store");
  call("mcp__fake__pic", NULL, NULL, &r);
  CHECK(r.exit_code == 0 && r.nattach == 1 && r.attach &&
            strcmp(r.attach[0].mime, "image/png") == 0 &&
            strcmp(r.attach[0].origin, "mcp") == 0 &&
            r.attach[0].width == 1 && r.attach[0].height == 1,
        "image content stored and attached");
  CHECK(r.out && strstr(r.out, "a chart\n[image ") &&
            strstr(r.out, "shown to you as an image") &&
            strstr(r.out, "not shown:"),
        "one line per image, bad data falls back to text");
  if (r.nattach == 1) {
    char full[OS_PATH_MAX];
    CHECK(cst_attach_full_path(acfg.session_path, &r.attach[0], full,
                               sizeof(full)) == 0 &&
              access(full, R_OK) == 0,
          "stored file exists");
  }
  cst_tool_result_free(&r);
  cst_agent_destroy(g_agent);
  g_agent = NULL;
  test_rmrf(sdir);
  test_wp6_mcp_perm_behavior();

  volatile int cancel = 1;
  os_set_cancel_flag(&cancel);
  double t0 = os_now_ms();
  call("mcp__fake__hang", NULL, NULL, &r);
  CHECK(r.exit_code == 1 && r.out && strstr(r.out, "cancelled") &&
            os_now_ms() - t0 < 5000,
        "cancel stops waiting");
  cst_tool_result_free(&r);
  os_set_cancel_flag(NULL);

  call("mcp__fake__crash", NULL, NULL, &r);
  CHECK(r.exit_code == 1 && r.out && strstr(r.out, "fake crash"),
        "crash reported with the stderr tail");
  cst_tool_result_free(&r);
  n = cst_mcp_info(mi, CST_MCP_MAX);
  f = info_of("fake", mi, n);
  CHECK(f && f->state == CST_MCP_EXITED, "crashed server marked exited");
  call("mcp__fake__echo", "n", "1", &r);
  CHECK(r.exit_code == 1 && r.out && strstr(r.out, "not running"),
        "calls after a crash fail fast");
  cst_tool_result_free(&r);

  cst_mcp_stop_all();
  CHECK(!cst_tool_find("mcp__fake__echo"), "stop unregisters tools");
  cst_mcp_counts(&ready, &total);
  CHECK(total == 0, "stop forgets configs");

  /* a live server stops cleanly too */
  CHECK(cst_mcp_add_config_json("fake2", cfg, NULL, "user") == 0, "re-add");
  cst_mcp_start_all(g_tmp);
  cst_mcp_wait_ready(10000);
  CHECK(cst_tool_find("mcp__fake2__echo"), "second server ready");
  t0 = os_now_ms();
  cst_mcp_stop_all();
  CHECK(os_now_ms() - t0 < 3000, "stop is prompt");

  g_http_stop = 1;
  pthread_join(http_th, NULL);
  test_sock_close(g_http_listen);
  curl_global_cleanup();

  if (nfail) {
    fprintf(stderr, "test_mcp: %d failure(s)\n", nfail);
    return 1;
  }
  printf("test_mcp: OK\n");
  return 0;
}
