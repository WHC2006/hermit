#define _POSIX_C_SOURCE 200809L

#include "cst_agent.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cst_test_util.h"

/* Auto-compaction must use the documented budget: 75% of the model's context
 * window, capped at 256K tokens. A 48K/24K cap once made every 128K+ model
 * compact after a single ordinary turn, so the session never grew. */

static int nfail;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

#define USAGE(n)                                                               \
  "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":" n                     \
  ",\"completion_tokens\":8}}\n\n"                                             \
  "data: [DONE]\n\n"

#define REPLY(s, n)                                                            \
  "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" s "\"},"        \
  "\"finish_reason\":null}]}\n\n"                                              \
  "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\""   \
  "}]}\n\n" USAGE(n)

typedef struct {
  int compactions;
  char last[160];
  char compact_msg[160];
} status_t;

static void on_status(const char *msg, void *ud) {
  status_t *s = ud;
  snprintf(s->last, sizeof(s->last), "%s", msg);
  if (strstr(msg, "compacting")) {
    s->compactions++;
    snprintf(s->compact_msg, sizeof(s->compact_msg), "%s", msg);
  }
}

static void fixture(const char *dir, const char *name, const char *body) {
  char p[2048];
  snprintf(p, sizeof(p), "%s/%s", dir, name);
  FILE *fp = fopen(p, "wb");
  EXPECT(fp != NULL, "write fixture");
  if (fp) {
    fputs(body, fp);
    fclose(fp);
  }
}

static cst_agent_t *make_agent(const char *root, const char *dir,
                               const char *model) {
  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", root);
  snprintf(cfg.session_path, sizeof(cfg.session_path), "%s/%s.jsonl", dir,
           model);
  snprintf(cfg.api_base, sizeof(cfg.api_base), "http://replay/v1");
  snprintf(cfg.model, sizeof(cfg.model), "%s", model);
  snprintf(cfg.provider, sizeof(cfg.provider), "deepseek");
  cfg.protocol = CST_PROTO_NATIVE_EOS;
  cfg.max_steps = 2;
  cfg.headless = 1;
  cfg.approval = CST_APPROVAL_AUTO;
  cst_agent_t *a = cst_agent_create(&cfg);
  EXPECT(a != NULL, "agent created");
  return a;
}

static int turn(cst_agent_t *a, const char *text, const status_t *st) {
  char err[512];
  cst_agent_hooks_t hooks;
  memset(&hooks, 0, sizeof(hooks));
  hooks.on_status = on_status;
  hooks.userdata = (void *)st;
  int rc = cst_agent_run_turn_ex(a, text, &hooks, err, sizeof(err));
  if (rc != 0)
    fprintf(stderr, "  turn \"%s\": %s\n", text, err);
  return rc;
}

/* 128K window -> 96K budget: 60K prompt tokens must not compact. */
static void test_under_budget(const char *root) {
  char dir[1100], sse[1200];
  snprintf(dir, sizeof(dir), "%s/glm", root);
  snprintf(sse, sizeof(sse), "%s/sse", dir);
  os_mkdir_p(sse, 0755);
  fixture(sse, "0000.sse", REPLY("one", "60000"));
  fixture(sse, "0001.sse", REPLY("two", "60000"));
  fixture(sse, "0002.sse", REPLY("a session summary", "60000"));
  fixture(sse, "0003.sse", REPLY("three", "60000"));
  setenv("CST_REPLAY_SSE", sse, 1);
  setenv("CST_RECORD_SSE", "", 1);
  unsetenv("CST_CTX_BUDGET");
  unsetenv("CST_CTX_WINDOW");
  cst_llm_trace_reset();

  cst_agent_t *a = make_agent(root, dir, "glm-4.7");
  if (!a)
    return;
  status_t st;
  memset(&st, 0, sizeof(st));
  EXPECT(turn(a, "hello", &st) == 0, "first turn");
  EXPECT(cst_agent_last_prompt_tokens(a) == 60000, "usage recorded");
  EXPECT(turn(a, "again", &st) == 0, "second turn");
  EXPECT(st.compactions == 0, "60K tokens in a 128K window is under budget");
  cst_usage_t u, last;
  cst_agent_usage(a, &u, &last);
  EXPECT(u.requests == 2, "no compaction request was spent");

  /* HERMIT_CTX_BUDGET still wins: 60K over a 50K request compacts once. */
  setenv("CST_CTX_BUDGET", "50000", 1);
  EXPECT(turn(a, "third", &st) == 0, "third turn");
  EXPECT(st.compactions == 1, "an explicit budget is honoured");
  EXPECT(strstr(st.compact_msg, "budget 50K") != NULL, "budget reported");
  cst_agent_usage(a, &u, &last);
  EXPECT(u.requests == 4, "compaction made exactly one extra request");
  unsetenv("CST_CTX_BUDGET");
  cst_agent_destroy(a);
}

/* 1M window -> budget is capped at 256K, not 750K. */
static void test_cap(const char *root) {
  char dir[1100], sse[1200];
  snprintf(dir, sizeof(dir), "%s/deepseek", root);
  snprintf(sse, sizeof(sse), "%s/sse", dir);
  os_mkdir_p(sse, 0755);
  fixture(sse, "0000.sse", REPLY("big", "500000"));
  fixture(sse, "0001.sse", REPLY("a session summary", "500000"));
  fixture(sse, "0002.sse", REPLY("after", "500000"));
  setenv("CST_REPLAY_SSE", sse, 1);
  setenv("CST_RECORD_SSE", "", 1);
  unsetenv("CST_CTX_BUDGET");
  unsetenv("CST_CTX_WINDOW");
  cst_llm_trace_reset();

  cst_agent_t *a = make_agent(root, dir, "deepseek-v4-pro");
  if (!a)
    return;
  status_t st;
  memset(&st, 0, sizeof(st));
  EXPECT(turn(a, "hello", &st) == 0, "first turn");
  EXPECT(cst_agent_last_prompt_tokens(a) == 500000, "big usage recorded");
  EXPECT(turn(a, "again", &st) == 0, "second turn");
  EXPECT(st.compactions == 1, "a 1M window still stops at 256K tokens");
  EXPECT(strstr(st.last, "budget 262K") != NULL ||
             strstr(st.compact_msg, "budget 262K") != NULL,
         "cap reported");
  cst_agent_destroy(a);
}

int main(void) {
  char root[1024];
  if (test_tmpdir(root, sizeof(root), "cst-ctx-budget") != 0) {
    fprintf(stderr, "cannot create a scratch dir\n");
    return 1;
  }
  setenv("CST_MCP_WAIT_MS", "0", 1);
  setenv("XDG_CONFIG_HOME", root, 1); /* no real models.json or caches */
  test_under_budget(root);
  test_cap(root);
  test_rmrf(root);
  if (nfail) {
    fprintf(stderr, "test_ctx_budget: %d failed\n", nfail);
    return 1;
  }
  printf("test_ctx_budget: OK\n");
  return 0;
}
