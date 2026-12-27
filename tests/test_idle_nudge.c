#define _POSIX_C_SOURCE 200809L
/* Idle nudge (G1): non-empty text with no tool calls injects request-only
 * NUDGE_IDLE once (default IDLE_RETRIES=1), then accepts a confirming reply.
 * Plan mode and IDLE_RETRIES=0 must not inject. */
#include "cJSON.h"
#include "cst_agent.h"
#include "cst_test_util.h"
#include "cst_util.h"
#include "os_compat.h"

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

#undef TEXT
#define TEXT(s)                                                                \
  "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" s "\"},"        \
  "\"finish_reason\":null}]}\n\n"                                              \
  "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}"  \
  "]}\n\n"                                                                     \
  "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":10,\"completion_"        \
  "tokens\":5}}\n\n"                                                           \
  "data: [DONE]\n\n"

#define TOOL(id, name, args)                                                   \
  "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"  \
  "\"id\":\"" id "\",\"type\":\"function\",\"function\":{\"name\":\"" name     \
  "\",\"arguments\":\"" args "\"}}]},\"finish_reason\":null}]}\n\n"            \
  "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"           \
  "\"tool_calls\"}]}\n\n"                                                      \
  "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":10,\"completion_"        \
  "tokens\":5}}\n\n"                                                           \
  "data: [DONE]\n\n"

static void write_file(const char *dir, const char *name, const char *body) {
  char p[2048];
  snprintf(p, sizeof(p), "%s/%s", dir, name);
  FILE *fp = fopen(p, "wb");
  EXPECT(fp != NULL, "write fixture");
  if (fp) {
    fputs(body, fp);
    fclose(fp);
  }
}

static cJSON *load_req(const char *dir, int seq) {
  char p[2048];
  snprintf(p, sizeof(p), "%s/%04d.req.json", dir, seq);
  FILE *fp = fopen(p, "rb");
  if (!fp)
    return NULL;
  cst_buf_t b = {0};
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
    cst_buf_append(&b, buf, n);
  fclose(fp);
  cJSON *j = b.buf ? cJSON_Parse(b.buf) : NULL;
  cst_buf_free(&b);
  return j;
}

static const cJSON *msgs_of(const cJSON *req) {
  return cJSON_GetObjectItemCaseSensitive(req, "messages");
}

static const char *str_of(const cJSON *o, const char *key) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
  return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int any_msg_has(const cJSON *req, const char *needle) {
  const cJSON *m;
  cJSON_ArrayForEach(m, msgs_of(req)) {
    const char *s = str_of(m, "content");
    if (s && strstr(s, needle))
      return 1;
  }
  return 0;
}

static int last_msg_has(const cJSON *req, const char *needle) {
  const cJSON *arr = msgs_of(req);
  int n = cJSON_GetArraySize(arr);
  if (n <= 0)
    return 0;
  const char *s = str_of(cJSON_GetArrayItem(arr, n - 1), "content");
  return s && strstr(s, needle) != NULL;
}

static cst_agent_t *make_agent(const char *root, const char *sess) {
  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", root);
  snprintf(cfg.session_path, sizeof(cfg.session_path), "%s/%s", root, sess);
  snprintf(cfg.api_base, sizeof(cfg.api_base), "http://replay/v1");
  snprintf(cfg.model, sizeof(cfg.model), "deepseek-flash");
  snprintf(cfg.provider, sizeof(cfg.provider), "deepseek");
  cfg.protocol = CST_PROTO_NATIVE_EOS;
  cfg.max_steps = 6;
  cfg.headless = 1;
  cfg.approval = CST_APPROVAL_AUTO;
  return cst_agent_create(&cfg);
}

static int run_turn(cst_agent_t *a, const char *text) {
  char err[512];
  int rc = cst_agent_run_turn(a, text, err, sizeof(err));
  if (rc != 0)
    fprintf(stderr, "  turn \"%s\": %s\n", text, err);
  return rc;
}

/* Default: idle text → NUDGE_IDLE on next request → confirming reply ends. */
static void test_idle_default(const char *root) {
  char dir[1100], sse[1200], rec[1200];
  snprintf(dir, sizeof(dir), "%s/idle", root);
  snprintf(sse, sizeof(sse), "%s/sse", dir);
  snprintf(rec, sizeof(rec), "%s/rec", dir);
  os_mkdir_p(sse, 0755);
  write_file(sse, "0000.sse",
             TEXT("You should run make test locally to verify."));
  write_file(sse, "0001.sse", TEXT("Nothing else needed; the answer stands."));
  setenv("CST_REPLAY_SSE", sse, 1);
  setenv("CST_RECORD_SSE", rec, 1);
  unsetenv("CST_IDLE_RETRIES");
  unsetenv("HERMIT_IDLE_RETRIES");
  cst_llm_trace_reset();

  cst_agent_t *a = make_agent(root, "idle.jsonl");
  EXPECT(a != NULL, "idle agent");
  if (!a)
    return;
  EXPECT(run_turn(a, "please fix the bug and prove it") == 0, "idle turn");

  cJSON *r0 = load_req(rec, 0);
  cJSON *r1 = load_req(rec, 1);
  EXPECT(r0 && r1, "two requests (reply + idle nudge)");
  EXPECT(r1 && last_msg_has(r1, "Your previous reply ended without tool calls"),
         "second request carries NUDGE_IDLE");
  EXPECT(r1 && any_msg_has(r1, "run make test locally"),
         "idle assistant text was persisted as progress");
  /* Nudge is request-only: session must not keep the [cst] idle string. */
  int nudge_in_session = 0;
  cst_session_t *sess = cst_agent_session(a);
  for (int i = 0; i < cst_session_count(sess); i++) {
    const cst_message_t *m = cst_session_get(sess, i);
    if (m->content && strstr(m->content, "Your previous reply ended without tool calls"))
      nudge_in_session = 1;
  }
  EXPECT(!nudge_in_session, "NUDGE_IDLE is not persisted in the session");
  cJSON_Delete(r0);
  cJSON_Delete(r1);
  cst_agent_destroy(a);
}

/* Plan mode: text-only plan reply must not get an idle nudge. */
static void test_idle_plan_exempt(const char *root) {
  char dir[1100], sse[1200], rec[1200];
  snprintf(dir, sizeof(dir), "%s/plan", root);
  snprintf(sse, sizeof(sse), "%s/sse", dir);
  snprintf(rec, sizeof(rec), "%s/rec", dir);
  os_mkdir_p(sse, 0755);
  write_file(sse, "0000.sse", TEXT("Step 1 read foo. Step 2 edit. Step 3 test."));
  setenv("CST_REPLAY_SSE", sse, 1);
  setenv("CST_RECORD_SSE", rec, 1);
  unsetenv("CST_IDLE_RETRIES");
  cst_llm_trace_reset();

  cst_agent_t *a = make_agent(root, "plan.jsonl");
  EXPECT(a != NULL, "plan agent");
  if (!a)
    return;
  cst_agent_config_mut(a)->plan_mode = 1;
  EXPECT(run_turn(a, "plan how to fix it") == 0, "plan turn");
  cJSON *r0 = load_req(rec, 0);
  cJSON *r1 = load_req(rec, 1);
  EXPECT(r0 != NULL, "one request recorded");
  EXPECT(r1 == NULL, "plan mode does not inject idle");
  cJSON_Delete(r0);
  cJSON_Delete(r1);
  cst_agent_destroy(a);
}

/* Tools already ran: a final summary must not get idle. */
static void test_idle_after_tools(const char *root) {
  char dir[1100], sse[1200], rec[1200];
  snprintf(dir, sizeof(dir), "%s/after", root);
  snprintf(sse, sizeof(sse), "%s/sse", dir);
  snprintf(rec, sizeof(rec), "%s/rec", dir);
  os_mkdir_p(sse, 0755);
  write_file(root, "a.txt", "hello\n");
  write_file(sse, "0000.sse",
             TOOL("c1", "read_file", "{\\\"path\\\":\\\"a.txt\\\"}"));
  write_file(sse, "0001.sse", TEXT("Read a.txt; contents are hello."));
  setenv("CST_REPLAY_SSE", sse, 1);
  setenv("CST_RECORD_SSE", rec, 1);
  unsetenv("CST_IDLE_RETRIES");
  cst_llm_trace_reset();

  cst_agent_t *a = make_agent(root, "after.jsonl");
  EXPECT(a != NULL, "after-tools agent");
  if (!a)
    return;
  EXPECT(run_turn(a, "read a.txt") == 0, "tool then summary");
  cJSON *r0 = load_req(rec, 0);
  cJSON *r1 = load_req(rec, 1);
  cJSON *r2 = load_req(rec, 2);
  EXPECT(r0 && r1, "tool call + summary requests");
  EXPECT(r2 == NULL, "no idle after tools already ran");
  EXPECT(r1 && !last_msg_has(r1, "Your previous reply ended without tool calls"),
         "summary request is not an idle nudge");
  cJSON_Delete(r0);
  cJSON_Delete(r1);
  cJSON_Delete(r2);
  cst_agent_destroy(a);
}

/* Claiming done with open todos triggers completion_repair once. */
static void test_todo_repair(const char *root) {
  char dir[1100], sse[1200], rec[1200];
  snprintf(dir, sizeof(dir), "%s/todo", root);
  snprintf(sse, sizeof(sse), "%s/sse", dir);
  snprintf(rec, sizeof(rec), "%s/rec", dir);
  os_mkdir_p(sse, 0755);
  write_file(sse, "0000.sse",
             TOOL("c1", "todo_write",
                  "{\\\"todos\\\":\\\"[ ] fix bug\\\\n[ ] verify\\\"}"));
  write_file(sse, "0001.sse", TEXT("All done, bug is fixed."));
  write_file(sse, "0002.sse",
             TOOL("c2", "todo_write",
                  "{\\\"todos\\\":\\\"[x] fix bug\\\\n[x] verify\\\"}"));
  write_file(sse, "0003.sse", TEXT("Todos closed; verified."));
  setenv("CST_REPLAY_SSE", sse, 1);
  setenv("CST_RECORD_SSE", rec, 1);
  /* Avoid idle stealing the open-todo path: tools already ran before claim. */
  setenv("CST_IDLE_RETRIES", "0", 1);
  cst_llm_trace_reset();

  cst_agent_t *a = make_agent(root, "todo.jsonl");
  EXPECT(a != NULL, "todo agent");
  if (!a)
    return;
  EXPECT(run_turn(a, "fix and verify") == 0, "todo repair turn");
  cJSON *r2 = load_req(rec, 2);
  EXPECT(r2 && any_msg_has(r2, "Open todo items remain"),
         "open-todo completion_repair injected");
  cJSON_Delete(r2);
  cst_agent_destroy(a);
  unsetenv("CST_IDLE_RETRIES");
}

int main(void) {
  char root[1024];
  if (test_tmpdir(root, sizeof(root), "cst-idle") != 0) {
    fprintf(stderr, "cannot create a scratch dir\n");
    return 1;
  }
  setenv("XDG_CONFIG_HOME", root, 1);
  setenv("CST_MCP_WAIT_MS", "0", 1);
  unsetenv("CST_CTX_WINDOW");
  unsetenv("CST_NO_CACHE_HINTS");

  test_idle_default(root);
  test_idle_plan_exempt(root);
  test_idle_after_tools(root);
  test_todo_repair(root);

  test_rmrf(root);
  if (nfail) {
    fprintf(stderr, "test_idle_nudge: %d failed\n", nfail);
    return 1;
  }
  printf("test_idle_nudge: OK\n");
  return 0;
}
