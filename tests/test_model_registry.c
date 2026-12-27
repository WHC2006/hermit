/* Model registry: built-in data, longest/most specific match, the user file,
 * the fetched cache and the env overrides. */
#define _POSIX_C_SOURCE 200809L

#include "cst_agent.h"
#include "cst_models.h"
#include "cst_test_util.h"
#include "os_compat.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int nfail;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static void test_builtin(void) {
  EXPECT(cst_models_builtin()[0] == '#', "embedded built-in is TOML");
  EXPECT(strstr(cst_models_builtin(), "[providers.minimax]") != NULL,
         "builtin has providers.minimax");
  EXPECT(cst_models_load_error()[0] == 0, "no load error");
  EXPECT(cst_provider_count() >= 4, "built-in providers");
  const cst_provider_t *p = cst_provider_at(0);
  EXPECT(p && strcmp(p->name, "minimax") == 0, "file order kept");
  p = cst_provider_find("deepseek");
  EXPECT(p && strcmp(p->model, "deepseek-flash") == 0 &&
             strcmp(p->key_env, "DEEPSEEK_API_KEY") == 0 &&
             strcmp(cst_provider_source(p), "built-in") == 0,
         "deepseek preset");
  EXPECT(cst_provider_proto_style(p) == CST_PROTO_OPENAI_COMPAT &&
             cst_provider_proto_supported(p),
         "deepseek is openai-compat");
  EXPECT(strcmp(cst_provider_proto_name(cst_provider_find("gemini")),
                "gemini-native") == 0,
         "gemini preset is gemini-native");
  EXPECT(cst_provider_proto_supported(cst_provider_find("gemini")),
         "gemini-native supported");
  EXPECT(strcmp(cst_provider_proto_name(cst_provider_find("gemini-openai")),
                "openai-compat") == 0,
         "gemini-openai keeps openai-compat endpoint");
  const cst_provider_t *anth = cst_provider_find("anthropic");
  EXPECT(anth &&
             cst_provider_proto_style(anth) == CST_PROTO_ANTHROPIC_MESSAGES &&
             cst_provider_proto_supported(anth),
         "builtin anthropic is anthropic-messages");

  cst_model_info_t mi;
  /* most specific rule per field: price from deepseek-v4-pro, context from
   * deepseek */
  cst_model_info("deepseek", "deepseek-v4-pro", &mi);
  EXPECT(mi.context == 1000000 && mi.vision == 0, "context inherited");
  EXPECT(mi.has_price && mi.price.miss == 9.0 && mi.price.offpeak_half,
         "longer match wins the price");
  EXPECT(strcmp(mi.source, "built-in") == 0, "source built-in");
  cst_model_info("deepseek", "deepseek-flash", &mi);
  EXPECT(mi.context == 1000000 && mi.vision == 1, "deepseek-flash takes images");
  cst_model_info("deepseek", "deepseek-chat", &mi);
  EXPECT(mi.vision == 1, "deepseek-chat is deepseek-flash");
  cst_model_info(NULL, "gpt-4o-mini-2024", &mi);
  /* x87 (i686) compares the literal at long double precision: no == here */
  EXPECT(fabs(mi.price.miss - 0.15) < 1e-12 && mi.context == 128000 &&
             mi.vision == 1,
         "gpt-4o-mini over gpt-4o");
  cst_model_info(NULL, "Qwen/Qwen2.5-VL-72B-Instruct", &mi);
  EXPECT(mi.vision == 1 && mi.context == 131072, "glob *-vl* + qwen prefix");
  cst_model_info(NULL, "zhipu/glm-4.5v", &mi);
  EXPECT(mi.vision == 1 && mi.context == 128000, "glm-*v*");
  cst_model_info(NULL, "glm-4-plus", &mi);
  EXPECT(mi.vision == -1, "glm without v: unknown");
  cst_model_info(NULL, "anthropic/some-new-model", &mi);
  EXPECT(mi.cache_style == CST_CACHE_ANTHROPIC, "vendor rule on the full id");
  cst_model_info(NULL, "totally-unknown", &mi);
  EXPECT(mi.context == 128000 && mi.vision == -1 && !mi.has_price &&
             strcmp(mi.source, "default") == 0,
         "defaults");
  char tag[48];
  cst_model_info(NULL, "gpt-4.1", &mi);
  cst_model_info_label(&mi, tag, sizeof(tag));
  EXPECT(strcmp(tag, "1M · vision") == 0, "label");

  /* Gemini preset: native Generative Language API; openai-compat kept as
   * gemini-openai. */
  const cst_provider_t *gm = cst_provider_find("gemini");
  EXPECT(gm && strcmp(gm->api_base,
                      "https://generativelanguage.googleapis.com") == 0 &&
             strcmp(gm->key_env, "GEMINI_API_KEY") == 0 &&
             strcmp(gm->model, "gemini-3.6-flash") == 0,
         "gemini preset");
  const cst_provider_t *gmo = cst_provider_find("gemini-openai");
  EXPECT(gmo && strstr(gmo->api_base, "/v1beta/openai") != NULL,
         "gemini-openai compat preset");
  /* the names people type resolve to native gemini */
  EXPECT(cst_provider_find("google") == gm, "google alias");
  EXPECT(cst_provider_find("google-ai") == gm, "google-ai alias");
  EXPECT(cst_provider_find("generativelanguage") == gm, "host alias");
  EXPECT(cst_provider_find("nonesuch") == NULL, "unknown stays unknown");
  cst_model_info("gemini", "gemini-3.6-flash", &mi);
  EXPECT(mi.context == 1048576 && mi.vision == 1 && mi.reasoning,
         "gemini chat model");
  /* an image generator is not a chat model: smaller window, no effort knob */
  cst_model_info("gemini", "gemini-3.1-flash-image-preview", &mi);
  EXPECT(mi.context == 65536 && !mi.reasoning, "gemini image model");
  char gem_tag[48];
  cst_model_info_label(&mi, gem_tag, sizeof(gem_tag));
  EXPECT(strcmp(gem_tag, "66K · vision") == 0, "image model label");
}

static const char *USER_JSON =
    "{\"providers\": {"
    "  \"deepseek\": {\"api_base\": \"https://proxy.example/v1\"},"
    "  \"local\": {\"api_base\": \"http://127.0.0.1:8000/v1\","
    "             \"key_env\": \"LOCAL_KEY\", \"default_model\": \"qwen3-32b\","
    "             \"models\": [\"qwen3-32b\", \"my-vl\"]}"
    "},"
    "\"models\": ["
    "  {\"match\": \"qwen3\", \"context\": 32768},"
    "  {\"match\": \"my-vl\", \"vision\": true, \"price\": {\"miss\": 1,"
    "   \"out\": 2, \"currency\": \"¥\"}}"
    "]}";

static void test_user(void) {
  char err[256];
  EXPECT(cst_models_load(cst_models_builtin(), USER_JSON, err, sizeof(err)) ==
             0,
         "load with legacy JSON user file");
  const cst_provider_t *ds = cst_provider_find("deepseek");
  EXPECT(ds && strcmp(ds->api_base, "https://proxy.example/v1") == 0 &&
             strcmp(ds->model, "deepseek-flash") == 0 &&
             strcmp(cst_provider_source(ds), "user") == 0,
         "user overrides one field, keeps the rest");
  const cst_provider_t *lp = cst_provider_find("local");
  EXPECT(lp && strcmp(lp->model, "qwen3-32b") == 0 &&
             strcmp(lp->key_env, "LOCAL_KEY") == 0,
         "user adds a provider");
  EXPECT(cst_provider_at(cst_provider_count() - 1) == lp, "appended last");

  cst_model_info_t mi;
  cst_model_info("local", "qwen3-32b", &mi);
  EXPECT(mi.context == 32768 && strcmp(mi.source, "user") == 0,
         "user rule beats built-in qwen");
  cst_model_info("local", "my-vl", &mi);
  EXPECT(mi.vision == 1 && mi.has_price && mi.price.hit == 1 &&
             mi.price.write == 1 && strcmp(mi.price.currency, "¥") == 0,
         "user price, hit/write default to miss");

  /* passback follows the provider name even behind a proxy base */
  cst_model_caps_t caps;
  cst_model_caps("deepseek", "https://proxy.example/v1", "deepseek-flash",
                 &caps);
  EXPECT(caps.reasoning_passback && caps.prefix_completion, "caps by name");

  char names[128][128];
  int n = cst_models_list(NULL, names, 128);
  int seen = 0;
  for (int i = 0; i < n; i++)
    seen += strcmp(names[i], "my-vl") == 0;
  EXPECT(seen == 1, "picker list includes user models");

  EXPECT(cst_models_load(cst_models_builtin(), "{not json", err, sizeof(err)) !=
             0 &&
             err[0],
         "bad user file reported");
}

static const char *USER_TOML =
    "[providers.deepseek]\n"
    "api_base = \"https://toml-proxy.example/v1\"\n"
    "\n"
    "[providers.claude]\n"
    "api_base = \"https://api.anthropic.com\"\n"
    "key_env = \"ANTHROPIC_API_KEY\"\n"
    "default_model = \"claude-sonnet-4\"\n"
    "models = [\"claude-sonnet-4\"]\n"
    "api_style = \"anthropic-messages\"\n"
    "\n"
    "[[models]]\n"
    "match = \"claude-sonnet\"\n"
    "context = 200000\n";

static void test_user_toml(void) {
  char err[256];
  EXPECT(cst_models_load(cst_models_builtin(), USER_TOML, err, sizeof(err)) ==
             0,
         "load providers.toml override");
  const cst_provider_t *ds = cst_provider_find("deepseek");
  EXPECT(ds && strcmp(ds->api_base, "https://toml-proxy.example/v1") == 0 &&
             strcmp(ds->model, "deepseek-flash") == 0,
         "TOML overrides one field");
  const cst_provider_t *cl = cst_provider_find("claude");
  EXPECT(cl && strcmp(cl->model, "claude-sonnet-4") == 0, "TOML adds provider");
  EXPECT(cst_provider_proto_style(cl) == CST_PROTO_ANTHROPIC_MESSAGES, "style");
  EXPECT(cst_provider_proto_supported(cl), "anthropic-messages implemented");
  EXPECT(cst_provider_proto_check("claude", err, sizeof(err)) == 0,
         "proto check allows anthropic");
  EXPECT(cst_provider_proto_check("deepseek", err, sizeof(err)) == 0,
         "openai-compat ok");

  /* File on disk: providers.toml wins over models.json */
  char path[1100], jpath[1100], dir[1100];
  EXPECT(cst_providers_user_path(path, sizeof(path)) == 0, "user toml path");
  EXPECT(cst_models_user_path(jpath, sizeof(jpath)) == 0, "legacy path");
  snprintf(dir, sizeof(dir), "%s", path);
  char *slash = strrchr(dir, '/');
  if (slash)
    *slash = 0;
  EXPECT(os_mkdir_p(dir, 0700) == 0, "config dir");
  FILE *f = fopen(path, "wb");
  EXPECT(f != NULL, "write providers.toml");
  if (f) {
    fputs("[providers.minimax]\napi_base = \"https://from-toml/v1\"\n", f);
    fclose(f);
  }
  f = fopen(jpath, "wb");
  EXPECT(f != NULL, "write models.json");
  if (f) {
    fputs("{\"providers\":{\"minimax\":{\"api_base\":\"https://from-json/v1\"}}}",
          f);
    fclose(f);
  }
  cst_models_reload();
  const cst_provider_t *mm = cst_provider_find("minimax");
  EXPECT(mm && strcmp(mm->api_base, "https://from-toml/v1") == 0,
         "providers.toml beats models.json");
}

static void test_cache(void) {
  cst_models_load(cst_models_builtin(), NULL, NULL, 0);
  cst_model_meta_t m[3];
  memset(m, 0, sizeof(m));
  snprintf(m[0].id, sizeof(m[0].id), "anthropic/claude-sonnet-4");
  m[0].context = 1000000;
  m[0].vision = -1;
  snprintf(m[1].id, sizeof(m[1].id), "deepseek-flash");
  m[1].vision = 1; /* API claims vision */
  m[1].has_price = 1;
  m[1].miss = 0.5;
  m[1].hit = 0.1;
  m[1].write = 0.5;
  m[1].out = 1;
  snprintf(m[2].id, sizeof(m[2].id), "brand-new");
  m[2].vision = -1;
  EXPECT(cst_models_cache_save("teamorouter", "https://x/v1", m, 3) == 0,
         "cache saved");

  cst_model_info_t mi;
  cst_model_info("teamorouter", "anthropic/claude-sonnet-4", &mi);
  EXPECT(mi.context == 1000000, "API context beats built-in");
  EXPECT(mi.vision == 1 && mi.cache_style == CST_CACHE_ANTHROPIC,
         "missing API fields fall through to built-in");
  EXPECT(strcmp(mi.source, "api+built-in") == 0, "source lists both");
  cst_model_info("teamorouter", "deepseek-flash", &mi);
  EXPECT(mi.vision == 1 && mi.price.miss == 0.5 &&
             strcmp(mi.price.currency, "$") == 0,
         "API vision and USD price");
  cst_model_info("deepseek", "deepseek-flash", &mi);
  EXPECT(mi.price.miss == 2.0 && strcmp(mi.price.currency, "¥") == 0,
         "another provider's cache is not used");
  EXPECT(cst_model_context_tokens("anthropic/claude-sonnet-4") == 1000000,
         "no provider: any cache, exact id");

  cst_model_meta_t back[8];
  long age = -1;
  int n = cst_models_cache_load("teamorouter", back, 8, &age);
  EXPECT(n == 3 && age >= 0 && age < 60 &&
             strcmp(back[2].id, "brand-new") == 0,
         "cache reads back");
  EXPECT(cst_models_cache_load("openai", back, 8, &age) == -1, "no cache");
  EXPECT(cst_models_cache_save("../evil", NULL, m, 1) != 0,
         "provider name cannot leave the cache dir");

  /* a fresh process (reload) sees the file */
  cst_models_reload();
  cst_model_info("teamorouter", "anthropic/claude-sonnet-4", &mi);
  EXPECT(mi.context == 1000000, "cache survives a reload");
}

static void test_env(void) {
  cst_models_load(cst_models_builtin(), NULL, NULL, 0);
  setenv("CST_CTX_TOKENS", "4242", 1);
  setenv("CST_PRICE", "1,0.5,3", 1);
  cst_model_info_t mi;
  cst_model_info(NULL, "deepseek-flash", &mi);
  EXPECT(mi.context == 4242 && mi.price.miss == 1 && mi.price.write == 1 &&
             strstr(mi.source, "env"),
         "env overrides");
  unsetenv("CST_CTX_TOKENS");
  unsetenv("CST_PRICE");
  setenv("CST_NO_CACHE_HINTS", "1", 1);
  cst_model_caps_t caps;
  cst_model_caps("openai", NULL, "gpt-4.1", &caps);
  EXPECT(caps.cache_style == CST_CACHE_AUTO && caps.vision == 1,
         "no cache hints, vision kept");
  /* Wire dialect: the built-in gpt-6 rules ask for the Responses API, an
   * older model stays on Chat Completions, and the env var overrides both. */
  cst_model_caps("openai", NULL, "gpt-4.1", &caps);
  EXPECT(caps.api_style == CST_API_CHAT, "gpt-4.1 uses chat/completions");
  cst_model_caps("openai", NULL, "gpt-6-luna", &caps);
  EXPECT(caps.api_style == CST_API_RESPONSES, "gpt-6 uses /responses");
  setenv("CST_API_STYLE", "responses", 1);
  cst_model_caps("openai", NULL, "gpt-4.1", &caps);
  EXPECT(caps.api_style == CST_API_RESPONSES, "CST_API_STYLE forces responses");
  setenv("CST_API_STYLE", "chat", 1);
  cst_model_caps("openai", NULL, "gpt-6-luna", &caps);
  EXPECT(caps.api_style == CST_API_CHAT, "CST_API_STYLE forces chat");
  unsetenv("CST_API_STYLE");
  unsetenv("CST_NO_CACHE_HINTS");
  setenv("CST_MODELS", "a, b:c", 1);
  char names[8][128];
  int n = cst_models_list("cur", names, 8);
  EXPECT(n == 4 && strcmp(names[1], "b") == 0 && strcmp(names[3], "cur") == 0,
         "CST_MODELS list");
  unsetenv("CST_MODELS");
}

int main(void) {
  char root[1024];
  if (test_tmpdir(root, sizeof(root), "cst-models") != 0) {
    fprintf(stderr, "cannot create a scratch dir\n");
    return 1;
  }
  setenv("XDG_CONFIG_HOME", root, 1); /* no real models.json or caches */
  unsetenv("CST_CTX_TOKENS");
  unsetenv("CST_PRICE");
  unsetenv("CST_MODELS");
  unsetenv("CST_NO_CACHE_HINTS");
  test_builtin();
  test_user();
  test_user_toml();
  test_cache();
  test_env();
  test_rmrf(root);
  if (nfail) {
    fprintf(stderr, "test_model_registry: %d failed\n", nfail);
    return 1;
  }
  printf("test_model_registry: OK\n");
  return 0;
}
