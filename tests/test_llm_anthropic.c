/* Anthropic Messages body + SSE decode (api_style=anthropic-messages). */
#define _POSIX_C_SOURCE 200809L

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_attach.h"
#include "cst_models.h"
#include "cst_test_util.h"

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

static cst_message_t msg(cst_role_t role, const char *content) {
  cst_message_t m;
  memset(&m, 0, sizeof(m));
  m.role = role;
  m.content = (char *)content;
  return m;
}

static void test_body_basic(void) {
  cst_message_t m[3] = {msg(CST_ROLE_SYSTEM, "you are helpful"),
                        msg(CST_ROLE_USER, "hi"),
                        msg(CST_ROLE_ASSISTANT, "hello")};
  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.model = "claude-sonnet-4";
  r.proto_style = CST_PROTO_ANTHROPIC_MESSAGES;
  r.msgs = m;
  r.nmsgs = 3;
  r.max_tokens = 1024;
  char *body = cst_llm_build_body(&r);
  EXPECT(body != NULL, "anthropic body built");
  cJSON *j = body ? cJSON_Parse(body) : NULL;
  free(body);
  EXPECT(j != NULL, "valid JSON");
  EXPECT(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "stream")), "stream");
  const cJSON *mt = cJSON_GetObjectItemCaseSensitive(j, "max_tokens");
  EXPECT(cJSON_IsNumber(mt) && mt->valuedouble == 1024, "max_tokens required");
  const cJSON *sys = cJSON_GetObjectItemCaseSensitive(j, "system");
  EXPECT(cJSON_IsString(sys) && strcmp(sys->valuestring, "you are helpful") == 0,
         "system extracted");
  const cJSON *msgs = cJSON_GetObjectItemCaseSensitive(j, "messages");
  EXPECT(cJSON_IsArray(msgs) && cJSON_GetArraySize(msgs) == 2,
         "system not in messages[]");
  const cJSON *u = cJSON_GetArrayItem(msgs, 0);
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(u, "role")->valuestring,
                "user") == 0,
         "user role");
  cJSON_Delete(j);
}

static void test_body_tools_and_results(void) {
  cst_message_t m[4];
  memset(m, 0, sizeof(m));
  m[0] = msg(CST_ROLE_USER, "read a.c");
  m[1] = msg(CST_ROLE_ASSISTANT, NULL);
  m[1].tool_calls_json =
      (char *)"[{\"id\":\"toolu_1\",\"type\":\"function\",\"function\":{"
              "\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\\\"a.c\\\"}\"}}]";
  m[2] = msg(CST_ROLE_TOOL, "int main(){}");
  snprintf(m[2].tool_call_id, sizeof(m[2].tool_call_id), "toolu_1");
  m[3] = msg(CST_ROLE_USER, "ok?");

  const char *tools_json =
      "[{\"type\":\"function\",\"function\":{\"name\":\"read_file\","
      "\"description\":\"read a file\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{"
      "\"type\":\"string\"}},\"required\":[\"path\"]}}}]";

  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.model = "claude-sonnet-4";
  r.proto_style = CST_PROTO_ANTHROPIC_MESSAGES;
  r.msgs = m;
  r.nmsgs = 4;
  r.enable_tools = 1;
  r.tools_json = tools_json;
  char *body = cst_llm_build_body(&r);
  EXPECT(body != NULL, "tools body");
  cJSON *j = cJSON_Parse(body);
  free(body);

  const cJSON *tools = cJSON_GetObjectItemCaseSensitive(j, "tools");
  EXPECT(cJSON_IsArray(tools) && cJSON_GetArraySize(tools) == 1, "one tool");
  const cJSON *t0 = cJSON_GetArrayItem(tools, 0);
  EXPECT(cJSON_GetObjectItemCaseSensitive(t0, "name") &&
             strcmp(cJSON_GetObjectItemCaseSensitive(t0, "name")->valuestring,
                    "read_file") == 0,
         "anthropic tool name flat");
  EXPECT(cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(t0, "input_schema")),
         "input_schema");

  const cJSON *msgs = cJSON_GetObjectItemCaseSensitive(j, "messages");
  /* user → assistant(tool_use) → user(tool_result + follow-up), no back-to-back
   * same roles. */
  EXPECT(cJSON_GetArraySize(msgs) == 3, "user/assistant/user(tool_result+ok)");
  const cJSON *as = cJSON_GetArrayItem(msgs, 1);
  const cJSON *ac = cJSON_GetObjectItemCaseSensitive(as, "content");
  EXPECT(cJSON_IsArray(ac) && cJSON_GetArraySize(ac) == 1, "tool_use block");
  const cJSON *tu = cJSON_GetArrayItem(ac, 0);
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(tu, "type")->valuestring,
                "tool_use") == 0,
         "type tool_use");
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(tu, "id")->valuestring,
                "toolu_1") == 0,
         "tool id");
  const cJSON *input = cJSON_GetObjectItemCaseSensitive(tu, "input");
  EXPECT(cJSON_IsObject(input) &&
             strcmp(cJSON_GetObjectItemCaseSensitive(input, "path")->valuestring,
                    "a.c") == 0,
         "arguments parsed to object");

  const cJSON *tr_msg = cJSON_GetArrayItem(msgs, 2);
  const cJSON *trc = cJSON_GetObjectItemCaseSensitive(tr_msg, "content");
  EXPECT(cJSON_IsArray(trc) && cJSON_GetArraySize(trc) >= 2,
         "tool_result + follow-up text in one user message");
  const cJSON *tr = cJSON_GetArrayItem(trc, 0);
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(tr, "type")->valuestring,
                "tool_result") == 0,
         "tool_result");
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(tr, "tool_use_id")->valuestring,
                "toolu_1") == 0,
         "tool_use_id");
  cJSON_Delete(j);
}

static void test_body_cache_system(void) {
  cst_message_t m[2] = {msg(CST_ROLE_SYSTEM, "sys"), msg(CST_ROLE_USER, "hi")};
  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.model = "claude-sonnet-4";
  r.proto_style = CST_PROTO_ANTHROPIC_MESSAGES;
  r.msgs = m;
  r.nmsgs = 2;
  r.cache_style = CST_CACHE_ANTHROPIC;
  r.cache_ttl = "1h";
  char *body = cst_llm_build_body(&r);
  cJSON *j = cJSON_Parse(body);
  free(body);
  const cJSON *sys = cJSON_GetObjectItemCaseSensitive(j, "system");
  EXPECT(cJSON_IsArray(sys), "system as content blocks when caching");
  const cJSON *b0 = cJSON_GetArrayItem(sys, 0);
  const cJSON *cc = cJSON_GetObjectItemCaseSensitive(b0, "cache_control");
  EXPECT(cJSON_IsObject(cc) &&
             strcmp(cJSON_GetObjectItemCaseSensitive(cc, "type")->valuestring,
                    "ephemeral") == 0,
         "cache_control on system");
  cJSON_Delete(j);
}

static void test_openai_compat_untouched(void) {
  cst_message_t m[1] = {msg(CST_ROLE_USER, "hi")};
  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.model = "gpt-4.1";
  r.proto_style = CST_PROTO_OPENAI_COMPAT;
  r.msgs = m;
  r.nmsgs = 1;
  char *body = cst_llm_build_body(&r);
  cJSON *j = cJSON_Parse(body);
  free(body);
  EXPECT(cJSON_GetObjectItemCaseSensitive(j, "messages") != NULL, "openai msgs");
  EXPECT(cJSON_GetObjectItemCaseSensitive(j, "system") == NULL,
         "no anthropic system field");
  EXPECT(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
             cJSON_GetObjectItemCaseSensitive(j, "stream_options"),
             "include_usage")),
         "openai stream_options kept");
  cJSON_Delete(j);
}

#define MAX_CALLS 8
typedef struct {
  char text[8192];
  size_t text_len;
  int ncalls;
  char ids[MAX_CALLS][64];
  char names[MAX_CALLS][64];
  char *args[MAX_CALLS];
  int nopen;
} capture_t;

static void on_delta(const char *d, size_t n, void *ud) {
  capture_t *c = ud;
  if (c->text_len + n < sizeof(c->text)) {
    memcpy(c->text + c->text_len, d, n);
    c->text_len += n;
    c->text[c->text_len] = 0;
  }
}

static void on_tool(const char *id, const char *name, const char *args,
                    const char *extra, void *ud) {
  (void)extra;
  capture_t *c = ud;
  if (c->ncalls >= MAX_CALLS)
    return;
  int i = c->ncalls++;
  snprintf(c->ids[i], sizeof(c->ids[i]), "%s", id ? id : "");
  snprintf(c->names[i], sizeof(c->names[i]), "%s", name ? name : "");
  c->args[i] = args ? strdup(args) : NULL;
}

static void on_open(int index, const char *id, const char *name, void *ud) {
  (void)index;
  (void)id;
  (void)name;
  ((capture_t *)ud)->nopen++;
}

static void capture_free(capture_t *c) {
  for (int i = 0; i < c->ncalls; i++)
    free(c->args[i]);
}

static char g_dir[256];

static void write_fixture(const char *sse) {
  char path[512];
  snprintf(path, sizeof(path), "%s/0000.sse", g_dir);
  FILE *fp = fopen(path, "wb");
  fputs(sse, fp);
  fclose(fp);
}

static void test_stream_text_and_tool(void) {
  write_fixture(
      "event: message_start\n"
      "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\","
      "\"type\":\"message\",\"role\":\"assistant\",\"content\":[],"
      "\"usage\":{\"input_tokens\":40,\"output_tokens\":0}}}\n\n"
      "event: content_block_start\n"
      "data: {\"type\":\"content_block_start\",\"index\":0,"
      "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":0,"
      "\"delta\":{\"type\":\"text_delta\",\"text\":\"Hi \"}}\n\n"
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":0,"
      "\"delta\":{\"type\":\"text_delta\",\"text\":\"there\"}}\n\n"
      "event: content_block_stop\n"
      "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
      "event: content_block_start\n"
      "data: {\"type\":\"content_block_start\",\"index\":1,"
      "\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_x\","
      "\"name\":\"read_file\",\"input\":{}}}\n\n"
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":1,"
      "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":"
      "\"{\\\"path\\\"\"}}\n\n"
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":1,"
      "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":"
      "\":\\\"a.c\\\"}\"}}\n\n"
      "event: content_block_stop\n"
      "data: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
      "event: message_delta\n"
      "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":"
      "\"tool_use\"},\"usage\":{\"output_tokens\":22}}\n\n"
      "event: message_stop\n"
      "data: {\"type\":\"message_stop\"}\n\n");

  setenv("CST_REPLAY_SSE", g_dir, 1);
  setenv("CST_REPLAY_CHUNK", "64", 1);
  cst_llm_trace_reset();

  capture_t c;
  memset(&c, 0, sizeof(c));
  cst_llm_stats_t st;
  memset(&st, 0, sizeof(st));
  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.api_base = "https://api.anthropic.com";
  r.model = "claude-sonnet-4";
  r.proto_style = CST_PROTO_ANTHROPIC_MESSAGES;
  r.on_delta = on_delta;
  r.on_native_tool = on_tool;
  r.on_native_open = on_open;
  r.userdata = &c;
  r.stats = &st;
  char err[256];
  int rc = cst_llm_chat_stream(&r, err, sizeof(err));
  EXPECT(rc == 0, "anthropic replay ok");
  EXPECT(strstr(c.text, "Hi there") != NULL, "text deltas");
  EXPECT(c.nopen == 1, "tool open");
  EXPECT(c.ncalls == 1 && strcmp(c.names[0], "read_file") == 0, "tool name");
  EXPECT(strcmp(c.ids[0], "toolu_x") == 0, "tool id");
  EXPECT(c.args[0] && strcmp(c.args[0], "{\"path\":\"a.c\"}") == 0,
         "json args reassembled");
  EXPECT(strcmp(st.finish_reason, "tool_calls") == 0, "stop_reason mapped");
  EXPECT(st.prompt_tokens == 40 && st.completion_tokens == 22, "usage");
  capture_free(&c);
  unsetenv("CST_REPLAY_SSE");
}

static void test_attachment_paths_and_for_user(void) {
  char sess[512], err[256], lpath[1024];
  snprintf(sess, sizeof(sess), "%s/paths.jsonl", g_dir);
  static const unsigned char png[32] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A,
                                        '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R',
                                        0, 0, 0, 2, 0, 0, 0, 2};
  cst_attachment_t *img = cst_attach_import_bytes(
      sess, "shot.png", (const char *)png, sizeof(png), err, sizeof(err));
  EXPECT(img != NULL, "image stored");
  if (!img)
    return;
  EXPECT(cst_attach_local_path(sess, img, lpath, sizeof(lpath)) == 0,
         "local path resolved");
  cst_attachment_t delivered;
  memset(&delivered, 0, sizeof(delivered));
  snprintf(delivered.id, sizeof(delivered.id), "art-1");
  snprintf(delivered.rel, sizeof(delivered.rel), "art-delivered.txt");
  snprintf(delivered.name, sizeof(delivered.name), "secret-delivered.txt");
  snprintf(delivered.mime, sizeof(delivered.mime), "text/plain");
  delivered.for_user = 1;
  cst_attachment_t both[2] = {*img, delivered};
  cst_message_t m[1];
  m[0] = msg(CST_ROLE_USER, "look");
  m[0].attach = both;
  m[0].nattach = 2;
  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.model = "claude-sonnet-4";
  r.proto_style = CST_PROTO_ANTHROPIC_MESSAGES;
  r.msgs = m;
  r.nmsgs = 1;
  r.max_tokens = 1024;
  r.session_path = sess;
  char *body = cst_llm_build_body(&r);
  EXPECT(body && strstr(body, lpath) != NULL,
         "anthropic body names the attachment's local path");
  EXPECT(body && strstr(body, "secret-delivered") == NULL,
         "for_user artifact never enters the anthropic request");
  free(body);
  r.images_off = 1;
  body = cst_llm_build_body(&r);
  EXPECT(body && strstr(body, "local path: ") && strstr(body, lpath) != NULL,
         "omitted image still names its local path");
  EXPECT(body && strstr(body, "secret-delivered") == NULL,
         "for_user artifact adds no note");
  free(body);
  cst_attach_free(img);
}

static void test_builtin_provider(void) {
  const cst_provider_t *p = cst_provider_find("anthropic");
  EXPECT(p != NULL, "builtin anthropic preset");
  EXPECT(p && cst_provider_proto_style(p) == CST_PROTO_ANTHROPIC_MESSAGES,
         "api_style anthropic-messages");
  EXPECT(p && cst_provider_proto_supported(p), "anthropic supported now");
  char err[256];
  EXPECT(cst_provider_proto_check("anthropic", err, sizeof(err)) == 0,
         "proto check ok");
}

int main(void) {
  if (test_tmpdir(g_dir, sizeof(g_dir), "cst-anth-test") != 0)
    return 1;
  test_body_basic();
  test_body_tools_and_results();
  test_body_cache_system();
  test_openai_compat_untouched();
  test_stream_text_and_tool();
  test_attachment_paths_and_for_user();
  test_builtin_provider();
  if (test_rmrf(g_dir) != 0)
    fprintf(stderr, "warning: cleanup failed\n");
  if (nfail) {
    fprintf(stderr, "test_llm_anthropic: %d failed\n", nfail);
    return 1;
  }
  printf("test_llm_anthropic: OK\n");
  return 0;
}
