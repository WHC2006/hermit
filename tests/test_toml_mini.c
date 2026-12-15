/* Focused providers.toml parser: round-trip shape into cJSON. */
#define _POSIX_C_SOURCE 200809L

#include "cJSON.h"
#include "cst_toml.h"

#include <stdio.h>
#include <string.h>

static int nfail;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static void test_basic(void) {
  const char *src =
      "# comment\n"
      "[providers.demo]\n"
      "api_base = \"https://example/v1\"\n"
      "key_env = \"DEMO_KEY\"\n"
      "default_model = \"m1\"\n"
      "models = [\"m1\", \"m2\"]\n"
      "api_style = \"openai-compat\"\n"
      "reasoning_passback = true\n"
      "effort = \"passthrough\"\n"
      "\n"
      "[[models]]\n"
      "match = \"m1\"\n"
      "context = 128000\n"
      "vision = true\n"
      "price = { currency = \"$\", miss = 1.5, hit = 0.1, out = 2 }\n"
      "\n"
      "[[models]]\n"
      "match = \"m2\"\n"
      "api = \"responses\"\n";
  char err[256];
  cJSON *doc = cst_toml_parse(src, err, sizeof(err));
  EXPECT(doc != NULL && err[0] == 0, "parses");
  if (!doc)
    return;
  cJSON *p = cJSON_GetObjectItemCaseSensitive(
      cJSON_GetObjectItemCaseSensitive(doc, "providers"), "demo");
  EXPECT(cJSON_IsObject(p), "providers.demo");
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(p, "api_base")->valuestring,
                "https://example/v1") == 0,
         "api_base");
  EXPECT(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(p, "reasoning_passback")),
         "bool");
  cJSON *ms = cJSON_GetObjectItemCaseSensitive(p, "models");
  EXPECT(cJSON_IsArray(ms) && cJSON_GetArraySize(ms) == 2, "models array");
  cJSON *rules = cJSON_GetObjectItemCaseSensitive(doc, "models");
  EXPECT(cJSON_IsArray(rules) && cJSON_GetArraySize(rules) == 2, "[[models]]");
  cJSON *r0 = cJSON_GetArrayItem(rules, 0);
  EXPECT(cJSON_GetObjectItemCaseSensitive(r0, "context")->valuedouble == 128000,
         "context int");
  cJSON *price = cJSON_GetObjectItemCaseSensitive(r0, "price");
  EXPECT(cJSON_IsObject(price) &&
             cJSON_GetObjectItemCaseSensitive(price, "miss")->valuedouble ==
                 1.5,
         "inline price");
  cJSON *r1 = cJSON_GetArrayItem(rules, 1);
  EXPECT(strcmp(cJSON_GetObjectItemCaseSensitive(r1, "api")->valuestring,
                "responses") == 0,
         "api field");
  cJSON_Delete(doc);
}

static void test_reject(void) {
  char err[256];
  cJSON *doc = cst_toml_parse("[providers.x\napi_base=\"a\"\n", err, sizeof(err));
  EXPECT(doc == NULL && err[0], "bad header reported");
  EXPECT(cst_text_looks_json("  {\"a\":1}") == 1, "json detect");
  EXPECT(cst_text_looks_json("  # toml\n[a]\n") == 0, "toml detect");
  EXPECT(cst_text_looks_json("[providers.x]\n") == 0, "table is toml");
}

int main(void) {
  test_basic();
  test_reject();
  if (nfail) {
    fprintf(stderr, "test_toml_mini: %d failed\n", nfail);
    return 1;
  }
  printf("test_toml_mini: OK\n");
  return 0;
}
