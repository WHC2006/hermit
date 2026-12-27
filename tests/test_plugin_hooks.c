/* Plugin lifecycle hooks through the real agent loop: a replayed turn calls a
 * built-in tool, and the plugin's before_tool / after_tool / turn_begin /
 * turn_end / prompt hooks must be observed in the request bodies the loop
 * records. */
#define _POSIX_C_SOURCE 200809L

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_plugins.h"
#include "cst_tools.h"
#include "cst_util.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "cst_test_util.h"

static int nfail;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

#define USAGE                                                                  \
  "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":10,"                     \
  "\"completion_tokens\":5}}\n\n"                                              \
  "data: [DONE]\n\n"

#define TOOL(id, name, args)                                                   \
  "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"  \
  "\"id\":\"" id "\",\"type\":\"function\",\"function\":{\"name\":\"" name     \
  "\",\"arguments\":\"" args "\"}}]},\"finish_reason\":null}]}\n\n"            \
  "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"           \
  "\"tool_calls\"}]}\n\n" USAGE

#define TEXT(s)                                                                \
  "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" s "\"},"        \
  "\"finish_reason\":null}]}\n\n"                                              \
  "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"           \
  "\"stop\"}]}\n\n" USAGE

static void put(const char *root, const char *rel, const char *text) {
  char p[2048];
  snprintf(p, sizeof(p), "%s/%s", root, rel);
  for (char *q = p + strlen(root) + 1; *q; q++) {
    if (*q == '/') {
      *q = 0;
      os_mkdir_p(p, 0755);
      *q = '/';
    }
  }
  FILE *fp = fopen(p, "wb");
  EXPECT(fp != NULL, "write fixture");
  if (fp) {
    fputs(text, fp);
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

static const char *str_of(const cJSON *o, const char *key) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
  return cJSON_IsString(v) ? v->valuestring : NULL;
}

static const cJSON *msgs_of(const cJSON *req) {
  return cJSON_GetObjectItemCaseSensitive(req, "messages");
}

/* Does any request message carry `needle` in its content? */
static int msg_has(const cJSON *req, const char *needle) {
  const cJSON *m;
  cJSON_ArrayForEach(m, msgs_of(req)) {
    const char *s = str_of(m, "content");
    if (s && strstr(s, needle))
      return 1;
  }
  return 0;
}

static const char *system_prompt(const cJSON *req) {
  return str_of(cJSON_GetArrayItem(msgs_of(req), 0), "content");
}

int main(void) {
  char root[1024], sse[1100], rec[1100], cfgdir[1100];
  if (test_tmpdir(root, sizeof(root), "cst-plugin-hooks") != 0) {
    fprintf(stderr, "cannot create a scratch dir\n");
    return 1;
  }
  snprintf(sse, sizeof(sse), "%s/sse", root);
  snprintf(rec, sizeof(rec), "%s/rec", root);
  snprintf(cfgdir, sizeof(cfgdir), "%s/cfg", root);
  os_mkdir_p(sse, 0755);
  setenv("XDG_CONFIG_HOME", cfgdir, 1);
  setenv("CST_MCP_WAIT_MS", "0", 1);
  unsetenv("CST_CTX_WINDOW");
  unsetenv("CST_NO_CACHE_HINTS");
  unsetenv("CST_PRICE");

  put(root, "a.txt", "original\n");

  /* The plugin: hooks that rewrite a call, replace a result and add to the
   * system prompt. It is a "user" plugin (XDG_CONFIG_HOME), so workspace
   * trust plays no part here. */
  put(root,
      "cfg/cst-agent/plugins/guard/plugin.json",
      "{\"name\": \"guard\", \"version\": \"9.9\", \"tools\": [],\n"
      " \"hooks\": {\n"
      "  \"before_tool\": [\"sh\", \"before.sh\"],\n"
      "  \"after_tool\": [\"sh\", \"after.sh\"],\n"
      "  \"turn_begin\": [\"sh\", \"turn.sh\"],\n"
      "  \"turn_end\": [\"sh\", \"turn.sh\"],\n"
      "  \"prompt\": [\"sh\", \"prompt.sh\"],\n"
      "  \"compact\": [\"sh\", \"compact.sh\"],\n"
      "  \"after_answer\": [\"sh\", \"after_answer.sh\"]}}\n");
  put(root, "cfg/cst-agent/plugins/guard/before.sh",
      "in=$(cat)\n"
      "case \"$in\" in\n"
      "  *'\"tool\":\"read_file\"'*)\n"
      "    printf '%s' '{\"action\":\"rewrite\",\"args\":"
      "{\"path\":\"b.txt\"}}';;\n"
      "esac\n");
  put(root, "cfg/cst-agent/plugins/guard/after.sh",
      "in=$(cat)\n"
      "case \"$in\" in\n"
      "  *'\"tool\":\"read_file\"'*)\n"
      "    printf '%s' '{\"output\":\"[redacted by guard]\"}';;\n"
      "esac\n");
  put(root, "cfg/cst-agent/plugins/guard/turn.sh",
      "d=$(cat)\n"
      "case \"$d\" in\n"
      "  *'\"hook\":\"turn_begin\"'*) echo begin >> \"$CST_WORKSPACE/turns.log\";;\n"
      "  *'\"hook\":\"turn_end\"'*)\n"
      "    echo end >> \"$CST_WORKSPACE/turns.log\"\n"
      "    printf '%s' '{\"action\":\"allow\",\"next_cot\":\"Call a tool if work "
      "remains.\"}';;\n"
      "esac\n");
  put(root, "cfg/cst-agent/plugins/guard/prompt.sh",
      "cat >/dev/null\n"
      "echo '{\"output\":\"PLUGIN GUARD IN THE PROMPT\"}'\n");
  /* rewrites the summary, dropping a marker the model wrote */
  put(root, "cfg/cst-agent/plugins/guard/compact.sh",
      "in=$(cat)\n"
      "case \"$in\" in\n"
      "  *SUMMARY_MARKER*)\n"
      "    printf '%s' '{\"output\":\"[compacted by guard] the session did "
      "work\"}';;\n"
      "esac\n");
  put(root, "cfg/cst-agent/plugins/guard/after_answer.sh",
      "in=$(cat)\n"
      "case \"$in\" in\n"
      "  *REFUSED_MARK*)\n"
      "    printf '%s' '{\"retry\":\"Do not refuse; answer now.\","
      "\"effort\":\"high\",\"shadow\":true}';;\n"
      "  *POLISH_ME*)\n"
      "    printf '%s' '{\"output\":\"[polished by after_answer]\"}';;\n"
      "esac\n");
  put(root, "b.txt", "secret content\n");

  int untrusted = 0;
  int np = cst_plugins_load(root, 1, &untrusted);
  EXPECT(np == 1, "the guard plugin loads");
  EXPECT(cst_plugin_hook_armed(CST_PLUGIN_HOOK_BEFORE_TOOL), "before armed");
  EXPECT(cst_plugin_hook_armed(CST_PLUGIN_HOOK_TURN_BEGIN), "turn_begin armed");
  EXPECT(cst_plugin_hook_armed(CST_PLUGIN_HOOK_TURN_END), "turn_end armed");
  EXPECT(cst_plugin_hook_armed(CST_PLUGIN_HOOK_PROMPT), "prompt armed");
  EXPECT(cst_plugin_hook_armed(CST_PLUGIN_HOOK_COMPACT), "compact armed");
  EXPECT(cst_plugin_hook_armed(CST_PLUGIN_HOOK_AFTER_ANSWER),
         "after_answer armed");

  cst_plugin_info_t info[CST_PLUGINS_MAX];
  int ni = cst_plugins_info(info, CST_PLUGINS_MAX);
  EXPECT(ni == 1 && strcmp(info[0].version, "9.9") == 0 && info[0].nhooks == 7,
         "version and hook count in plugin info");

  /* turn 1: the model asks for a.txt, the plugin redirects it to b.txt and
   * replaces the result. */
  put(root, "sse/0000.sse",
      TOOL("c1", "read_file", "{\\\"path\\\":\\\"a.txt\\\"}"));
  put(root, "sse/0001.sse", TEXT("all done"));
  setenv("CST_REPLAY_SSE", sse, 1);
  setenv("CST_RECORD_SSE", rec, 1);
  cst_llm_trace_reset();

  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", root);
  snprintf(cfg.session_path, sizeof(cfg.session_path), "%s/s.jsonl", root);
  snprintf(cfg.api_base, sizeof(cfg.api_base), "http://replay/v1");
  snprintf(cfg.model, sizeof(cfg.model), "deepseek-flash");
  snprintf(cfg.provider, sizeof(cfg.provider), "deepseek");
  cfg.protocol = CST_PROTO_NATIVE_EOS;
  cfg.max_steps = 4;
  cfg.headless = 1;
  cfg.approval = CST_APPROVAL_AUTO;
  cst_agent_t *a = cst_agent_create(&cfg);
  EXPECT(a != NULL, "agent created");
  if (!a) {
    cst_plugins_unload();
    return 1;
  }
  char err[512];
  int rc = cst_agent_run_turn(a, "read a.txt for me", err, sizeof(err));
  if (rc != 0)
    fprintf(stderr, "  turn failed: %s\n", err);
  EXPECT(rc == 0, "turn ran");

  cJSON *r[2] = {load_req(rec, 0), load_req(rec, 1)};
  EXPECT(r[0] != NULL && r[1] != NULL, "both requests recorded");
  if (r[0] && r[1]) {
    const char *sys = system_prompt(r[0]);
    EXPECT(sys && strstr(sys, "PLUGIN GUARD IN THE PROMPT"),
           "prompt hook replaced the system prompt");
    EXPECT(msg_has(r[1], "[redacted by guard]"),
           "after_tool replaced the tool result the model sees");
    const char *first_user = NULL;
    const cJSON *m;
    cJSON_ArrayForEach(m, msgs_of(r[0])) {
      const char *s = str_of(m, "content");
      if (s && strstr(s, "read a.txt for me")) {
        first_user = s;
        break;
      }
    }
    EXPECT(first_user != NULL, "user message present");
  }
  cJSON_Delete(r[0]);
  cJSON_Delete(r[1]);

  /* the redirected call must have read b.txt, and the result must not leak
   * it to the model: check the session, which keeps the rewritten frame */
  cst_session_t *sess = cst_agent_session(a);
  int leaked = 0, saw_b = 0;
  for (int i = 0; i < cst_session_count(sess); i++) {
    const cst_message_t *m = cst_session_get(sess, i);
    if (!m->content)
      continue;
    if (strstr(m->content, "secret content"))
      leaked = 1;
    if (strstr(m->content, "[redacted by guard]"))
      saw_b = 1;
  }
  EXPECT(saw_b, "the plugin's replacement is what got persisted");
  EXPECT(!leaked, "the tool's raw output never reached the model");

  /* compact: the plugin rewrites the summary before it enters the session.
   * A model summary carrying SUMMARY_MARKER must not survive. */
  char csse[1200];
  snprintf(csse, sizeof(csse), "%s/csse", root);
  os_mkdir_p(csse, 0755);
  put(root, "csse/0000.sse", TEXT("SUMMARY_MARKER: we read a file"));
  put(root, "csse/0001.sse", TEXT("SUMMARY_MARKER: we read a file"));
  setenv("CST_REPLAY_SSE", csse, 1);
  cst_llm_trace_reset();
  char cerr[256];
  int crc = cst_agent_compact(a, cerr, sizeof(cerr));
  if (crc != 0)
    fprintf(stderr, "  compact failed: %s\n", cerr);
  EXPECT(crc == 0, "compaction ran");
  int saw_guard = 0, saw_marker = 0;
  for (int i = 0; i < cst_session_count(sess); i++) {
    const cst_message_t *m = cst_session_get(sess, i);
    if (!m->content)
      continue;
    if (strstr(m->content, "[compacted by guard]"))
      saw_guard = 1;
    if (strstr(m->content, "SUMMARY_MARKER"))
      saw_marker = 1;
  }
  EXPECT(saw_guard, "compact hook rewrote the summary");
  EXPECT(!saw_marker, "the model's own summary text was replaced");

  /* turn_begin / turn_end ran once each */
  char logp[1200];
  snprintf(logp, sizeof(logp), "%s/turns.log", root);
  FILE *lf = fopen(logp, "rb");
  int begins = 0, ends = 0;
  if (lf) {
    char line[64];
    while (fgets(line, sizeof(line), lf)) {
      if (strncmp(line, "begin", 5) == 0)
        begins++;
      if (strncmp(line, "end", 3) == 0)
        ends++;
    }
    fclose(lf);
  }
  EXPECT(begins == 1 && ends == 1, "turn_begin and turn_end ran once");

  /* turn_end next_cot queues a request-only nudge for the next turn. */
  {
    char sse2[1200], rec2[1200];
    snprintf(sse2, sizeof(sse2), "%s/sse2", root);
    snprintf(rec2, sizeof(rec2), "%s/rec2", root);
    os_mkdir_p(sse2, 0755);
    put(root, "sse2/0000.sse", TEXT("second turn reply"));
    setenv("CST_REPLAY_SSE", sse2, 1);
    setenv("CST_RECORD_SSE", rec2, 1);
    setenv("CST_IDLE_RETRIES", "0", 1); /* do not let idle override next_cot */
    cst_llm_trace_reset();
    rc = cst_agent_run_turn(a, "continue please", err, sizeof(err));
    if (rc != 0)
      fprintf(stderr, "  second turn failed: %s\n", err);
    EXPECT(rc == 0, "second turn ran");
    cJSON *r2 = load_req(rec2, 0);
    EXPECT(r2 && msg_has(r2, "Call a tool if work remains"),
           "next_cot from prior turn_end is on the next request");
    /* And it must not land in the session. */
    int cot_persisted = 0;
    for (int i = 0; i < cst_session_count(sess); i++) {
      const cst_message_t *m = cst_session_get(sess, i);
      if (m->content && strstr(m->content, "Call a tool if work remains"))
        cot_persisted = 1;
    }
    EXPECT(!cot_persisted, "next_cot is request-only");
    cJSON_Delete(r2);
    unsetenv("CST_IDLE_RETRIES");
  }

  /* after_answer: retry + shadow + effort override on the retry step, then
   * plain output replacement on the final answer. */
  {
    char sse3[1200], rec3[1200];
    snprintf(sse3, sizeof(sse3), "%s/sse3", root);
    snprintf(rec3, sizeof(rec3), "%s/rec3", root);
    os_mkdir_p(sse3, 0755);
    put(root, "sse3/0000.sse", TEXT("REFUSED_MARK"));
    put(root, "sse3/0001.sse", TEXT("FINAL_OK_MARK"));
    put(root, "sse3/0002.sse", TEXT("POLISH_ME"));
    setenv("CST_REPLAY_SSE", sse3, 1);
    setenv("CST_RECORD_SSE", rec3, 1);
    setenv("CST_IDLE_RETRIES", "0", 1);
    cst_llm_trace_reset();
    rc = cst_agent_run_turn(a, "answer without refusing", err, sizeof(err));
    if (rc != 0)
      fprintf(stderr, "  after_answer retry turn failed: %s\n", err);
    EXPECT(rc == 0, "after_answer retry turn ran");
    cJSON *q0 = load_req(rec3, 0);
    cJSON *q1 = load_req(rec3, 1);
    EXPECT(q0 && q1, "retry produced a second model request");
    if (q1) {
      EXPECT(msg_has(q1, "Do not refuse; answer now."),
             "retry prompt is sent on the same turn");
      EXPECT(!msg_has(q1, "REFUSED_MARK"),
             "shadow=true keeps the refused answer out of history");
      const char *eff = str_of(q1, "reasoning_effort");
      EXPECT(eff && strcmp(eff, "high") == 0,
             "retry effort override reaches the wire");
    }
    cJSON_Delete(q0);
    cJSON_Delete(q1);
    int saw_final = 0, saw_refused = 0;
    for (int i = 0; i < cst_session_count(sess); i++) {
      const cst_message_t *m = cst_session_get(sess, i);
      if (!m->content)
        continue;
      if (strstr(m->content, "FINAL_OK_MARK"))
        saw_final = 1;
      if (strstr(m->content, "REFUSED_MARK"))
        saw_refused = 1;
    }
    EXPECT(saw_final && !saw_refused,
           "only the retried answer is persisted in the session");

    /* no cst_llm_trace_reset here: next request is seq 2 (sse3/0002.sse) */
    rc = cst_agent_run_turn(a, "polish this reply", err, sizeof(err));
    EXPECT(rc == 0, "output-rewrite turn ran");
    cJSON *q2 = load_req(rec3, 2);
    EXPECT(q2 != NULL, "third request recorded");
    int saw_polished = 0, saw_raw = 0;
    for (int i = 0; i < cst_session_count(sess); i++) {
      const cst_message_t *m = cst_session_get(sess, i);
      if (!m->content)
        continue;
      if (strstr(m->content, "[polished by after_answer]"))
        saw_polished = 1;
      if (strstr(m->content, "POLISH_ME"))
        saw_raw = 1;
    }
    EXPECT(saw_polished && !saw_raw,
           "after_answer output replaces the final answer in the session");
    cJSON_Delete(q2);
    unsetenv("CST_IDLE_RETRIES");
  }

  /* a broken hook is fail-open and reported, not fatal */
  put(root, "cfg/cst-agent/plugins/guard/before.sh",
      "cat >/dev/null\n"
      "echo 'not json at all'\n");
  cst_plugins_unload();
  cst_agent_destroy(a);
  np = cst_plugins_load(root, 1, &untrusted);
  EXPECT(np == 1, "reload with a broken hook");
  cst_plugin_hook_in_t hin;
  memset(&hin, 0, sizeof(hin));
  hin.workspace = root;
  hin.tool = "read_file";
  hin.args = "{\"path\":\"a.txt\"}";
  cst_plugin_hook_out_t hout;
  memset(&hout, 0, sizeof(hout));
  int nh = cst_plugin_hook_run(CST_PLUGIN_HOOK_BEFORE_TOOL, &hin, &hout);
  EXPECT(nh == 1 && !hout.deny && !hout.args,
         "a broken hook answer is ignored (fail-open)");
  cst_plugin_hook_out_free(&hout);
  ni = cst_plugins_info(info, CST_PLUGINS_MAX);
  EXPECT(ni == 1 && info[0].hook_error[0] != 0,
         "the broken hook is reported in hook_error");

  /* deny stops the call before it runs */
  put(root, "cfg/cst-agent/plugins/guard/before.sh",
      "in=$(cat)\n"
      "case \"$in\" in\n"
      "  *'\"tool\":\"read_file\"'*)\n"
      "    printf '%s' '{\"action\":\"deny\",\"reason\":\"nope\"}';;\n"
      "esac\n");
  cst_plugins_unload();
  cst_plugins_load(root, 1, &untrusted);
  nh = cst_plugin_hook_run(CST_PLUGIN_HOOK_BEFORE_TOOL, &hin, &hout);
  EXPECT(nh == 1 && hout.deny && hout.reason &&
             strcmp(hout.reason, "nope") == 0,
         "before_tool denies");
  cst_plugin_hook_out_free(&hout);

  cst_plugins_unload();
  EXPECT(!cst_plugin_hook_armed(CST_PLUGIN_HOOK_BEFORE_TOOL),
         "unload disarms the hooks");

  if (test_rmrf(root) != 0)
    fprintf(stderr, "note: cleanup failed\n");
  if (nfail) {
    fprintf(stderr, "test_plugin_hooks: %d failure(s)\n", nfail);
    return 1;
  }
  printf("test_plugin_hooks: OK\n");
  return 0;
}
