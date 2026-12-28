#define _POSIX_C_SOURCE 200809L

#include "cst_agent.h"
#include "cJSON.h"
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

/* Regression: a tool-loop tail (assistant tool_calls + tool results + notes)
 * must never slide win_start to n, drop the current batch, or oscillate back. */
static void test_window_tool_loop_stable(const char *root) {
  char dir[1100];
  snprintf(dir, sizeof(dir), "%s/toolloop", root);
  os_mkdir_p(dir, 0755);
  setenv("CST_CTX_WINDOW", "10", 1);
  cst_agent_t *a = make_agent(root, dir, "glm-4.7");
  if (!a)
    return;
  cst_session_t *s = cst_agent_session(a);
  append_msg(s, CST_ROLE_USER, "the real task", NULL, NULL);
  for (int i = 0; i < 5; i++)
    append_msg(s, CST_ROLE_ASSISTANT, "progress note", NULL, NULL);

  char tc[1024];
  int off = snprintf(tc, sizeof(tc), "[");
  for (int i = 0; i < 9; i++)
    off += snprintf(tc + off, sizeof(tc) - (size_t)off,
                    "%s{\"id\":\"p%d\",\"type\":\"function\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{}\"}}",
                    i ? "," : "", i);
  snprintf(tc + off, sizeof(tc) - (size_t)off, "]");
  append_msg(s, CST_ROLE_ASSISTANT, "", tc, NULL);
  for (int i = 0; i < 9; i++) {
    char tid[16], body[64];
    snprintf(tid, sizeof(tid), "p%d", i);
    snprintf(body, sizeof(body), "[tool read_file exit=0]\nresult-%d", i);
    append_msg(s, CST_ROLE_TOOL, body, NULL, tid);
  }
  int n = cst_session_count(s);
  int ws1 = cst_agent_window_start(a);
  EXPECT(ws1 > 0 && ws1 < n, "window start stays inside the session");
  const cst_message_t *m = cst_session_get(s, ws1);
  EXPECT(m && !cst_message_is_tool_result(m),
         "tool-loop cut never lands on a tool result");
  /* All 9 tool results and their assistant call must survive the window. */
  EXPECT(ws1 <= n - 10, "parallel tool batch and its call are kept together");
  for (int k = 0; k < 20; k++)
    EXPECT(cst_agent_window_start(a) == ws1, "win_start is stable, no oscillation");
  cst_agent_destroy(a);
  unsetenv("CST_CTX_WINDOW");
}

/* Orphan tool results are dropped on native requests and missing results for
 * an assistant tool_calls batch get a placeholder answer. */
static void test_pairing_cleanup_on_wire(const char *root) {
  char dir[1100], sse[1200], rec[1200], reqp[1400];
  snprintf(dir, sizeof(dir), "%s/pair", root);
  snprintf(sse, sizeof(sse), "%s/sse", dir);
  snprintf(rec, sizeof(rec), "%s/rec", dir);
  os_mkdir_p(sse, 0755);
  fixture(sse, "0000.sse", REPLY("ok", "500"));
  cst_llm_trace_reset();
  setenv("CST_REPLAY_SSE", sse, 1);
  setenv("CST_RECORD_SSE", rec, 1);
  setenv("CST_CTX_BUDGET", "1000000", 1);
  unsetenv("CST_CTX_WINDOW");

  cst_agent_t *a = make_agent(root, dir, "glm-4.7");
  if (!a)
    return;
  cst_session_t *s = cst_agent_session(a);
  append_msg(s, CST_ROLE_USER, "seed task", NULL, NULL);
  append_msg(s, CST_ROLE_ASSISTANT, "",
             "[{\"id\":\"A\",\"type\":\"function\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{}\"}},"
             "{\"id\":\"B\",\"type\":\"function\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{}\"}}]",
             NULL);
  append_msg(s, CST_ROLE_TOOL, "[tool read_file exit=0]\nB-real-output", NULL, "B");
  append_msg(s, CST_ROLE_TOOL, "[tool other exit=0]\nORPHAN_Z_CONTENT", NULL, "Z");

  status_t st;
  memset(&st, 0, sizeof(st));
  EXPECT(turn(a, "continue now", &st) == 0, "pairing cleanup turn succeeds");

  snprintf(reqp, sizeof(reqp), "%s/0000.req.json", rec);
  FILE *fp = fopen(reqp, "rb");
  EXPECT(fp != NULL, "recorded request body exists");
  char *body = NULL;
  if (fp) {
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    body = malloc((size_t)sz + 1);
    if (body) {
      size_t got = fread(body, 1, (size_t)sz, fp);
      body[got] = 0;
    }
    fclose(fp);
  }
  EXPECT(body != NULL, "read recorded request body");
  EXPECT(body && strstr(body, "ORPHAN_Z_CONTENT") == NULL,
         "orphan tool result never reaches the wire");
  cJSON *rootj = body ? cJSON_Parse(body) : NULL;
  cJSON *msgs = rootj ? cJSON_GetObjectItemCaseSensitive(rootj, "messages") : NULL;
  EXPECT(cJSON_IsArray(msgs) && cJSON_GetArraySize(msgs) >= 4,
         "wire request has messages");
  if (cJSON_IsArray(msgs)) {
    const cJSON *m0 = cJSON_GetArrayItem(msgs, 0);
    const cJSON *m1 = cJSON_GetArrayItem(msgs, 1);
    EXPECT(m0 && strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(m0, "role")) ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(m0, "role")) : "", "system") == 0,
           "first wire message is system");
    EXPECT(m1 && strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(m1, "role")) ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(m1, "role")) : "", "user") == 0,
           "second wire message is user");
    int found_ab = 0, seen_a = 0, seen_b = 0, after_tools_user = 0, stray_tool = 0;
    int expect_next = 0; /* count of tool results still expected */
    cJSON_ArrayForEach(m0, msgs) {
      const char *role = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(m0, "role"));
      cJSON *tcs = cJSON_GetObjectItemCaseSensitive(m0, "tool_calls");
      if (role && strcmp(role, "assistant") == 0 && cJSON_IsArray(tcs) &&
          cJSON_GetArraySize(tcs) == 2) {
        found_ab = 1;
        expect_next = 2;
        continue;
      }
      if (role && strcmp(role, "tool") == 0) {
        const char *tid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(m0, "tool_call_id"));
        const char *content = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(m0, "content"));
        if (!expect_next || !tid) {
          stray_tool++;
        } else if (strcmp(tid, "A") == 0) {
          seen_a++;
          if (content && strstr(content, "tool result omitted")) expect_next--;
        } else if (strcmp(tid, "B") == 0) {
          seen_b++;
          if (content && strstr(content, "B-real-output")) expect_next--;
        }
      } else if (expect_next > 0) {
        expect_next = -100; /* non-tool message interrupted tool results */
      }
      (void)after_tools_user;
    }
    EXPECT(found_ab == 1 && seen_a == 1 && seen_b == 1 && expect_next == 0,
           "tool calls A and B each answered once immediately after call");
    EXPECT(stray_tool == 0, "no stray tool messages outside tool batches");
  }
  cJSON_Delete(rootj);
  free(body);
  cst_agent_destroy(a);
  unsetenv("CST_RECORD_SSE");
  unsetenv("CST_CTX_BUDGET");
}

/* Local token estimate triggers compaction even without provider usage. */
static void test_local_estimate_auto_compact(const char *root) {
  char dir[1100], sse[1200];
  snprintf(dir, sizeof(dir), "%s/locest", root);
  snprintf(sse, sizeof(sse), "%s/sse", dir);
  os_mkdir_p(sse, 0755);
  fixture(sse, "0000.sse", REPLY("summary after local estimate compact", "500"));
  fixture(sse, "0001.sse", REPLY("ok after compact", "500"));
  cst_llm_trace_reset();
  setenv("CST_REPLAY_SSE", sse, 1);
  setenv("CST_CTX_BUDGET", "10000", 1);
  setenv("CST_AUTO_COMPACT", "1", 1);
  unsetenv("CST_CTX_WINDOW");

  cst_agent_t *a = make_agent(root, dir, "glm-4.7");
  if (!a)
    return;
  cst_session_t *s = cst_agent_session(a);
  size_t chunk = 16 * 1024;
  char *big = malloc(chunk + 1);
  memset(big, 'y', chunk);
  big[chunk] = 0;
  for (int i = 0; i < 3; i++)
    append_msg(s, CST_ROLE_USER, big, NULL, NULL);
  free(big);

  long used = 0, budget = 0;
  EXPECT(cst_agent_last_prompt_tokens(a) < 10000,
         "prior prompt token count alone is below the 10K budget");
  EXPECT(cst_agent_auto_compact_needed(a, &used, &budget) == 1 && used >= budget,
         "local estimate alone marks compaction needed");

  status_t st;
  memset(&st, 0, sizeof(st));
  EXPECT(turn(a, "go", &st) == 0, "turn after local-estimate compact succeeds");
  EXPECT(st.compactions == 1, "auto-compact ran once from local estimate");
  cst_agent_destroy(a);

  /* CST_AUTO_COMPACT=0 must be respected. */
  setenv("CST_AUTO_COMPACT", "0", 1);
  a = make_agent(root, dir, "glm-4.7");
  if (a) {
    cst_session_t *s2 = cst_agent_session(a);
    append_msg(s2, CST_ROLE_USER, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", NULL, NULL);
    EXPECT(cst_agent_auto_compact_needed(a, NULL, NULL) == 0,
           "AUTO_COMPACT=0 disables auto compaction");
    cst_agent_destroy(a);
  }
  unsetenv("CST_AUTO_COMPACT");
  unsetenv("CST_CTX_BUDGET");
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
  test_window_tool_loop_stable(root);
  test_pairing_cleanup_on_wire(root);
  test_local_estimate_auto_compact(root);
  test_compact_sampling(root);
  test_rmrf(root);
  if (nfail) {
    fprintf(stderr, "test_ctx_budget: %d failed\n", nfail);
    return 1;
  }
  printf("test_ctx_budget: OK\n");
  return 0;
}
