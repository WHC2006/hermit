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
  setenv("CST_IDLE_RETRIES", "0", 1);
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
  setenv("CST_IDLE_RETRIES", "0", 1);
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
  {
    char arch[1400];
    snprintf(arch, sizeof(arch), "%s/deepseek-v4-pro.jsonl.archive", dir);
    FILE *af = fopen(arch, "rb");
    EXPECT(af != NULL, "pre-compaction transcript archived beside the session");
    if (af) {
      fseek(af, 0, SEEK_END);
      long alen = ftell(af);
      rewind(af);
      char *abuf = alen > 0 && alen < (4 << 20) ? malloc((size_t)alen + 1)
                                                : NULL;
      int found = 0;
      if (abuf) {
        size_t an = fread(abuf, 1, (size_t)alen, af);
        abuf[an] = 0;
        found = strstr(abuf, "hello") != NULL;
        free(abuf);
      }
      fclose(af);
      EXPECT(found, "archive holds the old transcript");
    }
  }
  cst_agent_destroy(a);
}

/* The window trim has two rules a test can pin without a network:
 *  (a) a local size estimate must trigger it even when no usage was reported;
 *  (b) the start must never be a tool result — its call would be gone. */
static void append_msg(cst_session_t *s, cst_role_t role, const char *content,
                       const char *tool_calls, const char *tool_call_id) {
  cst_message_t m;
  memset(&m, 0, sizeof(m));
  m.role = role;
  m.content = (char *)content;
  m.tool_calls_json = (char *)tool_calls;
  if (tool_call_id)
    snprintf(m.tool_call_id, sizeof(m.tool_call_id), "%s", tool_call_id);
  cst_session_append(s, &m);
}

/* Compaction must sample the tail: a summary built from the oldest 120 KB of a
 * long session describes work that was already finished and never sees the
 * current instruction. */
static void test_compact_sampling(const char *root) {
  char dir[1100];
  snprintf(dir, sizeof(dir), "%s/sample", root);
  os_mkdir_p(dir, 0755);
  cst_agent_t *a = make_agent(root, dir, "glm-4.7");
  if (!a)
    return;
  cst_session_t *s = cst_agent_session(a);
  char *frame = malloc(3000 + 1);
  if (!frame) {
    cst_agent_destroy(a);
    return;
  }
  memset(frame, 'm', 3000);
  frame[3000] = 0;
  memcpy(frame, "ANCIENT_MARKER", 14);
  append_msg(s, CST_ROLE_USER, frame, NULL, NULL);
  memset(frame, 'm', 14); /* the middles must not carry the same marker */
  for (int i = 0; i < 70; i++) /* ~140 KB of middles: past the 120 KB budget */
    append_msg(s, CST_ROLE_USER, frame, NULL, NULL);
  append_msg(s, CST_ROLE_USER, "RECENT_MARKER: the live instruction", NULL,
             NULL);

  char *blob = cst_agent_compact_blob(a);
  EXPECT(blob != NULL, "a compact blob is built");
  EXPECT(blob && strstr(blob, "RECENT_MARKER") != NULL,
         "the sample carries the most recent work");
  EXPECT(blob && strstr(blob, "ANCIENT_MARKER") == NULL,
         "the sample drops the oldest turns");
  EXPECT(blob && strstr(blob, "earlier message") != NULL,
         "the sample tells the model that older turns were left out");
  EXPECT(blob && strlen(blob) < 130000, "the sample respects its budget");
  free(blob);
  free(frame);
  cst_agent_destroy(a);
}

static void test_window_trim(const char *root) {
  char dir[1100];
  snprintf(dir, sizeof(dir), "%s/trim", root);
  os_mkdir_p(dir, 0755);
  setenv("CST_CTX_WINDOW", "4", 1);
  cst_agent_t *a = make_agent(root, dir, "glm-4.7");
  if (!a)
    return;
  cst_session_t *s = cst_agent_session(a);

  /* A cut that lands exactly on a tool result: it must slide forward.
   * CTX_WINDOW=4 keeps 2 of these 5 messages, i.e. the tool result and the
   * user turn after it, so the naive cut starts on the orphan. */
  append_msg(s, CST_ROLE_USER, "the task", NULL, NULL);
  append_msg(s, CST_ROLE_ASSISTANT, "", "[{\"id\":\"c1\"}]", NULL);
  append_msg(s, CST_ROLE_ASSISTANT, "working on it", NULL, NULL);
  append_msg(s, CST_ROLE_TOOL, "[tool c1 exit=0]\nok", NULL, "c1");
  append_msg(s, CST_ROLE_USER, "carry on", NULL, NULL);
  int ws = cst_agent_window_start(a);
  EXPECT(ws > 0, "CTX_WINDOW trimmed the window");
  const cst_message_t *m = cst_session_get(s, ws);
  EXPECT(m && m->role != CST_ROLE_SYSTEM, "window does not start at system");
  EXPECT(m && !(m->role == CST_ROLE_USER && m->tool_call_id[0]),
         "window never starts on a tool result");
  EXPECT(m && m->content && strcmp(m->content, "carry on") == 0,
         "window starts on the surviving user turn");
  cst_agent_destroy(a);
  unsetenv("CST_CTX_WINDOW");

  /* No usage report at all: the local estimate alone must trim. */
  snprintf(dir, sizeof(dir), "%s/trim2", root);
  os_mkdir_p(dir, 0755);
  a = make_agent(root, dir, "glm-4.7");
  if (!a)
    return;
  s = cst_agent_session(a);
  size_t chunk = 170 * 1024; /* 3 x 170 KiB -> ~127K tokens > 85% of 128K */
  for (int i = 0; i < 3; i++) {
    char *big = malloc(chunk + 1);
    if (!big)
      break;
    memset(big, 'x', chunk);
    big[chunk] = 0;
    append_msg(s, CST_ROLE_USER, big, NULL, NULL); /* copies */
    free(big);
  }

  int ws2 = cst_agent_window_start(a);
  EXPECT(ws2 > 0, "the local estimate trims on its own");
  const cst_message_t *m2 = cst_session_get(s, ws2);
  EXPECT(m2 && !(m2->role == CST_ROLE_USER && m2->tool_call_id[0]),
         "estimate-driven trim also starts on a boundary");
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
  test_window_trim(root);
  test_compact_sampling(root);
  test_rmrf(root);
  if (nfail) {
    fprintf(stderr, "test_ctx_budget: %d failed\n", nfail);
    return 1;
  }
  printf("test_ctx_budget: OK\n");
  return 0;
}
