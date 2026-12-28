/* Gemini native body + SSE decode (api_style=gemini-native). */
#define _POSIX_C_SOURCE 200809L

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_attach.h"
#include "cst_models.h"
#include "cst_test_util.h"
#include "cst_util.h"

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
  r.model = "gemini-3.6-flash";
  r.proto_style = CST_PROTO_GEMINI_NATIVE;
  r.msgs = m;
  r.nmsgs = 3;
  r.max_tokens = 1024;
  char *body = cst_llm_build_body(&r);
  EXPECT(body != NULL, "gemini body built");
  cJSON *j = body ? cJSON_Parse(body) : NULL;
  free(body);
  EXPECT(j != NULL, "valid JSON");
  const cJSON *si = cJSON_GetObjectItemCaseSensitive(j, "systemInstruction");
  EXPECT(cJSON_IsObject(si), "systemInstruction");
  const cJSON *contents = cJSON_GetObjectItemCaseSensitive(j, "contents");
  EXPECT(cJSON_IsArray(contents) && cJSON_GetArraySize(contents) == 2,
         "user + model in contents");
  const cJSON *u = cJSON_GetArrayItem(contents, 0);
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(u, "role")->valuestring,
                "user") == 0,
         "user role");
  const cJSON *mod = cJSON_GetArrayItem(contents, 1);
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(mod, "role")->valuestring,
                "model") == 0,
         "model role (not assistant)");
  const cJSON *gen = cJSON_GetObjectItemCaseSensitive(j, "generationConfig");
  const cJSON *mt = cJSON_GetObjectItemCaseSensitive(gen, "maxOutputTokens");
  EXPECT(cJSON_IsNumber(mt) && mt->valuedouble == 1024, "maxOutputTokens");
  cJSON_Delete(j);
}

static void test_body_tools_and_results(void) {
  cst_message_t m[4];
  memset(m, 0, sizeof(m));
  m[0] = msg(CST_ROLE_USER, "read a.c");
  m[1] = msg(CST_ROLE_ASSISTANT, NULL);
  m[1].tool_calls_json =
      (char *)"[{\"id\":\"call_1\",\"type\":\"function\",\"function\":{"
              "\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\\\"a.c\\\"}\"},"
              "\"extra_content\":{\"google\":{\"thought_signature\":\"sig42\"}}}]";
  m[2] = msg(CST_ROLE_TOOL, "int main(){}");
  snprintf(m[2].tool_call_id, sizeof(m[2].tool_call_id), "call_1");
  m[3] = msg(CST_ROLE_USER, "ok?");

  const char *tools_json =
      "[{\"type\":\"function\",\"function\":{\"name\":\"read_file\","
      "\"description\":\"read a file\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{"
      "\"type\":\"string\"}},\"required\":[\"path\"]}}}]";

  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.model = "gemini-3.6-flash";
  r.proto_style = CST_PROTO_GEMINI_NATIVE;
  r.msgs = m;
  r.nmsgs = 4;
  r.enable_tools = 1;
  r.tools_json = tools_json;
  char *body = cst_llm_build_body(&r);
  EXPECT(body != NULL, "tools body");
  cJSON *j = cJSON_Parse(body);
  free(body);

  const cJSON *tools = cJSON_GetObjectItemCaseSensitive(j, "tools");
  EXPECT(cJSON_IsArray(tools) && cJSON_GetArraySize(tools) == 1, "one tool wrap");
  const cJSON *decls = cJSON_GetObjectItemCaseSensitive(
      cJSON_GetArrayItem(tools, 0), "functionDeclarations");
  EXPECT(cJSON_IsArray(decls) && cJSON_GetArraySize(decls) == 1, "one decl");
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(decls, 0),
                                                 "name")
                    ->valuestring,
                "read_file") == 0,
         "function name");

  const cJSON *contents = cJSON_GetObjectItemCaseSensitive(j, "contents");
  /* user → model(functionCall) → user(functionResponse + follow-up) */
  EXPECT(cJSON_GetArraySize(contents) == 3, "three contents turns");
  const cJSON *as = cJSON_GetArrayItem(contents, 1);
  const cJSON *parts = cJSON_GetObjectItemCaseSensitive(as, "parts");
  EXPECT(cJSON_IsArray(parts) && cJSON_GetArraySize(parts) == 1, "fc part");
  const cJSON *p0 = cJSON_GetArrayItem(parts, 0);
  const cJSON *fc = cJSON_GetObjectItemCaseSensitive(p0, "functionCall");
  EXPECT(cJSON_IsObject(fc), "functionCall");
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(fc, "name")->valuestring,
                "read_file") == 0,
         "fc name");
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(fc, "id")->valuestring,
                "call_1") == 0,
         "fc id");
  const cJSON *args = cJSON_GetObjectItemCaseSensitive(fc, "args");
  EXPECT(cJSON_IsObject(args) &&
             strcmp(cJSON_GetObjectItemCaseSensitive(args, "path")->valuestring,
                    "a.c") == 0,
         "args object");
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(p0, "thoughtSignature")
                    ->valuestring,
                "sig42") == 0,
         "thoughtSignature echoed");

  const cJSON *tr_msg = cJSON_GetArrayItem(contents, 2);
  const cJSON *trc = cJSON_GetObjectItemCaseSensitive(tr_msg, "parts");
  EXPECT(cJSON_IsArray(trc) && cJSON_GetArraySize(trc) >= 2,
         "functionResponse + follow-up");
  const cJSON *fr =
      cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(trc, 0),
                                       "functionResponse");
  EXPECT(cJSON_IsObject(fr), "functionResponse");
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(fr, "name")->valuestring,
                "read_file") == 0,
         "response name from prior call");
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(fr, "id")->valuestring,
                "call_1") == 0,
         "response id");
  cJSON_Delete(j);
}

static void test_body_thinking_effort(void) {
  cst_message_t m[1] = {msg(CST_ROLE_USER, "hi")};
  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.model = "gemini-3.6-flash";
  r.proto_style = CST_PROTO_GEMINI_NATIVE;
  r.msgs = m;
  r.nmsgs = 1;
  r.reasoning_effort = "high";
  char *body = cst_llm_build_body(&r);
  cJSON *j = cJSON_Parse(body);
  free(body);
  const cJSON *gen = cJSON_GetObjectItemCaseSensitive(j, "generationConfig");
  const cJSON *tc = cJSON_GetObjectItemCaseSensitive(gen, "thinkingConfig");
  EXPECT(cJSON_IsObject(tc) &&
             strcmp(cJSON_GetObjectItemCaseSensitive(tc, "thinkingLevel")
                        ->valuestring,
                    "HIGH") == 0,
         "thinkingLevel HIGH");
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
  EXPECT(cJSON_GetObjectItemCaseSensitive(j, "contents") == NULL,
         "no gemini contents");
  EXPECT(cJSON_GetObjectItemCaseSensitive(j, "systemInstruction") == NULL,
         "no gemini systemInstruction");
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
  char *extras[MAX_CALLS];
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
  capture_t *c = ud;
  if (c->ncalls >= MAX_CALLS)
    return;
  int i = c->ncalls++;
  snprintf(c->ids[i], sizeof(c->ids[i]), "%s", id ? id : "");
  snprintf(c->names[i], sizeof(c->names[i]), "%s", name ? name : "");
  c->args[i] = args ? strdup(args) : NULL;
  c->extras[i] = extra && extra[0] ? strdup(extra) : NULL;
}

static void on_open(int index, const char *id, const char *name, void *ud) {
  (void)index;
  (void)id;
  (void)name;
  ((capture_t *)ud)->nopen++;
}

static void capture_free(capture_t *c) {
  for (int i = 0; i < c->ncalls; i++) {
    free(c->args[i]);
    free(c->extras[i]);
  }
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
      "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{"
      "\"text\":\"Hi \"}]}}],\"usageMetadata\":{\"promptTokenCount\":40,"
      "\"candidatesTokenCount\":1}}\n\n"
      "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{"
      "\"text\":\"there\"}]}}]}\n\n"
      "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{"
      "\"functionCall\":{\"name\":\"read_file\",\"args\":{\"path\":\"a.c\"}},"
      "\"thoughtSignature\":\"abc\"}]},\"finishReason\":\"STOP\"}],"
      "\"usageMetadata\":{\"promptTokenCount\":40,\"candidatesTokenCount\":22,"
      "\"cachedContentTokenCount\":5}}\n\n");

  setenv("CST_REPLAY_SSE", g_dir, 1);
  setenv("CST_REPLAY_CHUNK", "64", 1);
  cst_llm_trace_reset();

  capture_t c;
  memset(&c, 0, sizeof(c));
  cst_llm_stats_t st;
  memset(&st, 0, sizeof(st));
  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.api_base = "https://generativelanguage.googleapis.com";
  r.model = "gemini-3.6-flash";
  r.proto_style = CST_PROTO_GEMINI_NATIVE;
  r.on_delta = on_delta;
  r.on_native_tool = on_tool;
  r.on_native_open = on_open;
  r.userdata = &c;
  r.stats = &st;
  char err[256];
  int rc = cst_llm_chat_stream(&r, err, sizeof(err));
  EXPECT(rc == 0, "gemini replay ok");
  if (rc != 0)
    fprintf(stderr, "  err=%s\n", err);
  EXPECT(strstr(c.text, "Hi there") != NULL, "text deltas");
  EXPECT(c.nopen == 1, "tool open");
  EXPECT(c.ncalls == 1 && strcmp(c.names[0], "read_file") == 0, "tool name");
  EXPECT(strcmp(c.ids[0], "call_1") == 0, "synth id when API omits id");
  EXPECT(c.args[0] && strcmp(c.args[0], "{\"path\":\"a.c\"}") == 0,
         "json args");
  EXPECT(c.extras[0] && strstr(c.extras[0], "thought_signature") &&
             strstr(c.extras[0], "abc"),
         "extra carries thought_signature");
  EXPECT(strcmp(st.finish_reason, "tool_calls") == 0, "STOP+tool → tool_calls");
  EXPECT(st.prompt_tokens == 40 && st.completion_tokens == 22, "usage");
  EXPECT(st.cache_reported && st.cached_tokens == 5, "cached tokens");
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
  r.model = "gemini-3.6-flash";
  r.proto_style = CST_PROTO_GEMINI_NATIVE;
  r.msgs = m;
  r.nmsgs = 1;
  r.max_tokens = 1024;
  r.session_path = sess;
  char *body = cst_llm_build_body(&r);
  EXPECT(body && strstr(body, lpath) != NULL,
         "gemini body names the attachment's local path");
  EXPECT(body && strstr(body, "secret-delivered") == NULL,
         "for_user artifact never enters the gemini request");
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
  const cst_provider_t *p = cst_provider_find("gemini");
  EXPECT(p != NULL, "builtin gemini preset");
  EXPECT(p && cst_provider_proto_style(p) == CST_PROTO_GEMINI_NATIVE,
         "api_style gemini-native");
  EXPECT(p && cst_provider_proto_supported(p), "gemini-native supported");
  char err[256];
  EXPECT(cst_provider_proto_check("gemini", err, sizeof(err)) == 0,
         "proto check ok");
  const cst_provider_t *o = cst_provider_find("gemini-openai");
  EXPECT(o && cst_provider_proto_style(o) == CST_PROTO_OPENAI_COMPAT,
         "gemini-openai stays openai-compat");
}

static void test_utf8_cap_and_json_result_type(void) {
  char big[1200];
  memcpy(big, "{\"text\":\"", 9);
  size_t p = 9;
  while (p + 32 <= sizeof(big) - 16) {
    memcpy(big + p, "汉字测试abc", 15);
    p += 15;
  }
  const char *tail = "\",\"k\":1}";
  memcpy(big + p, tail, strlen(tail));
  p += strlen(tail);
  big[p] = 0;
  /* Whole string is a valid JSON object when not capped. */
  cJSON *chk = cJSON_Parse(big);
  EXPECT(cJSON_IsObject(chk), "fixture is valid JSON before cap");
  cJSON_Delete(chk);

  cst_message_t m[5];
  memset(m, 0, sizeof(m));
  m[0] = msg(CST_ROLE_SYSTEM, "sys \xfe");
  m[1] = msg(CST_ROLE_USER, "你好 \xe4\xb8");
  m[2] = msg(CST_ROLE_ASSISTANT, NULL);
  m[2].tool_calls_json =
      (char *)"[{\"id\":\"call_j\",\"type\":\"function\",\"function\":{"
              "\"name\":\"read_file\",\"arguments\":\"{}\"}}]";
  m[3] = msg(CST_ROLE_TOOL, big);
  snprintf(m[3].tool_call_id, sizeof(m[3].tool_call_id), "call_j");
  m[4] = msg(CST_ROLE_TOOL, "{\"ok\":true}");
  snprintf(m[4].tool_call_id, sizeof(m[4].tool_call_id), "call_small");

  cst_llm_request_t r;
  memset(&r, 0, sizeof(r));
  r.model = "gemini-3.6-flash";
  r.proto_style = CST_PROTO_GEMINI_NATIVE;
  r.msgs = m;
  r.nmsgs = 5;
  r.tool_out_cap = 101;
  char *body = cst_llm_build_body(&r);
  EXPECT(body && cst_utf8_valid(body, strlen(body)),
         "gemini wire JSON is valid UTF-8");
  cJSON *j = body ? cJSON_Parse(body) : NULL;
  free(body);
  EXPECT(j != NULL, "gemini wire JSON parses");
  if (!j)
    return;

  const cJSON *si = cJSON_GetObjectItemCaseSensitive(j, "systemInstruction");
  const cJSON *sip =
      si ? cJSON_GetObjectItemCaseSensitive(si, "parts") : NULL;
  const cJSON *si0 = cJSON_IsArray(sip) ? cJSON_GetArrayItem(sip, 0) : NULL;
  const cJSON *sit =
      si0 ? cJSON_GetObjectItemCaseSensitive(si0, "text") : NULL;
  EXPECT(cJSON_IsString(sit) && strcmp(sit->valuestring, "sys ?") == 0,
         "gemini systemInstruction sanitized");

  const cJSON *contents = cJSON_GetObjectItemCaseSensitive(j, "contents");
  int found_capped = 0, found_small = 0;
  const cJSON *cm;
  cJSON_ArrayForEach(cm, contents) {
    const cJSON *parts = cJSON_GetObjectItemCaseSensitive(cm, "parts");
    if (!cJSON_IsArray(parts))
      continue;
    const cJSON *pt;
    cJSON_ArrayForEach(pt, parts) {
      const cJSON *fr = cJSON_GetObjectItemCaseSensitive(pt, "functionResponse");
      if (!cJSON_IsObject(fr))
        continue;
      const cJSON *resp = cJSON_GetObjectItemCaseSensitive(fr, "response");
      const cJSON *res =
          resp ? cJSON_GetObjectItemCaseSensitive(resp, "result") : NULL;
      const cJSON *id = cJSON_GetObjectItemCaseSensitive(fr, "id");
      if (cJSON_IsString(id) && strcmp(id->valuestring, "call_j") == 0) {
        found_capped = 1;
        EXPECT(cJSON_IsString(res) &&
                   strstr(res->valuestring, "bytes omitted") != NULL &&
                   cst_utf8_valid(res->valuestring, strlen(res->valuestring)),
               "capped JSON tool output stays a UTF-8 string, not parsed");
      } else if (cJSON_IsString(id) &&
                 strcmp(id->valuestring, "call_small") == 0) {
        found_small = 1;
        EXPECT(cJSON_IsObject(res), "uncapped JSON tool output still object");
      }
    }
  }
  EXPECT(found_capped, "found capped functionResponse");
  EXPECT(found_small, "found small functionResponse (or parsed below)");
  cJSON_Delete(j);

  /* Second pass with larger cap: the big JSON object is NOT capped and stays
   * a JSON object with its "text" field intact. */
  r.nmsgs = 4;
  r.tool_out_cap = 4096;
  body = cst_llm_build_body(&r);
  j = body ? cJSON_Parse(body) : NULL;
  free(body);
  int found_big_obj = 0;
  if (j) {
    const cJSON *cm2;
    cJSON_ArrayForEach(cm2, cJSON_GetObjectItemCaseSensitive(j, "contents")) {
      const cJSON *parts = cJSON_GetObjectItemCaseSensitive(cm2, "parts");
      if (!cJSON_IsArray(parts))
        continue;
      const cJSON *pt;
      cJSON_ArrayForEach(pt, parts) {
        const cJSON *fr = cJSON_GetObjectItemCaseSensitive(pt, "functionResponse");
        if (!cJSON_IsObject(fr))
          continue;
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(fr, "id");
        if (!cJSON_IsString(id) || strcmp(id->valuestring, "call_j") != 0)
          continue;
        const cJSON *resp = cJSON_GetObjectItemCaseSensitive(fr, "response");
        const cJSON *res =
            resp ? cJSON_GetObjectItemCaseSensitive(resp, "result") : NULL;
        if (cJSON_IsObject(res) &&
            cJSON_IsString(cJSON_GetObjectItemCaseSensitive(res, "text")))
          found_big_obj = 1;
      }
    }
  }
  EXPECT(found_big_obj, "uncapped JSON tool result stays a JSON object");
  cJSON_Delete(j);
}

int main(void) {
  if (test_tmpdir(g_dir, sizeof(g_dir), "cst-gem-test") != 0)
    return 1;
  test_body_basic();
  test_body_tools_and_results();
  test_body_thinking_effort();
  test_openai_compat_untouched();
  test_stream_text_and_tool();
  test_attachment_paths_and_for_user();
  test_builtin_provider();
  test_utf8_cap_and_json_result_type();
  if (test_rmrf(g_dir) != 0)
    fprintf(stderr, "warning: cleanup failed\n");
  if (nfail) {
    fprintf(stderr, "test_llm_gemini: %d failed\n", nfail);
    return 1;
  }
  printf("test_llm_gemini: OK\n");
  return 0;
}
