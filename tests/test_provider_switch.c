/* Switching provider must move the base URL, not just the name.
 *
 * `cst_ps_apply_provider` is the pure part of the switch: given a config and
 * the provider it is switching to, it decides the base URL. The rule is
 * "keep the caller's scheme, take the provider's host and path", because an
 * explicit plain-http base means a local proxy that terminates TLS (the
 * browser demo). A pinned http base used to win over everything, so a switch
 * to another http provider kept sending requests to the old server; the
 * WebUI settings e2e caught it as five failures that all looked unrelated.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_agent.h"
#include "cst_models.h"
#include "cst_provider_switch.h"
#include "cst_test_util.h"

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

static const cst_provider_t *want(const char *name) {
  const cst_provider_t *p = cst_provider_find(name);
  if (!p)
    fprintf(stderr, "FAIL: no provider %s\n", name), exit(1);
  return p;
}

static void apply(cst_agent_config_t *cfg, const char *name) {
  cst_ps_apply_provider(cfg, want(name), "sk-test");
}

int main(void) {
  char root[1024];
  if (test_tmpdir(root, sizeof(root), "cst-ps") != 0) {
    fprintf(stderr, "cannot create a scratch dir\n");
    return 1;
  }
  setenv("XDG_CONFIG_HOME", root, 1); /* no real settings.json */

  const char *deepseek_base = want("deepseek")->api_base;
  const char *openai_base = want("openai")->api_base;
  EXPECT(strncmp(deepseek_base, "https://", 8) == 0, "presets are https");
  EXPECT(strncmp(openai_base, "https://", 8) == 0, "openai is https");

  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));

  /* 1. no explicit base: the provider's own URL, verbatim */
  apply(&cfg, "deepseek");
  EXPECT(strcmp(cfg.api_base, deepseek_base) == 0, "implicit base: preset");
  apply(&cfg, "openai");
  EXPECT(strcmp(cfg.api_base, openai_base) == 0, "implicit base follows the switch");
  EXPECT(strcmp(cfg.provider, "openai") == 0, "the name moves too");
  EXPECT(strcmp(cfg.api_key, "sk-test") == 0, "and the key");

  /* 2. an explicit https base (a real gateway): the pinned host wins */
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.api_base, sizeof(cfg.api_base), "https://gateway.example/v1");
  cfg.api_base_explicit = 1;
  apply(&cfg, "openai");
  EXPECT(strcmp(cfg.api_base, "https://gateway.example/v1") == 0,
         "explicit https base is kept (pick the host yourself)");
  EXPECT(strcmp(cfg.provider, "openai") == 0, "still switches the provider");

  /* 3. an explicit http base (the browser demo's local proxy): only the
   *    scheme is kept, the host and path come from the provider */
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:9/v1");
  cfg.api_base_explicit = 1;
  apply(&cfg, "openai");
  EXPECT(strncmp(cfg.api_base, "http://", 7) == 0 &&
             strcmp(cfg.api_base + 7, openai_base + 8) == 0,
         "explicit http base: proxy scheme, provider host");
  apply(&cfg, "deepseek");
  EXPECT(strncmp(cfg.api_base, "http://", 7) == 0 &&
             strcmp(cfg.api_base + 7, deepseek_base + 8) == 0,
         "and it keeps following the switch");

  /* 4. an http provider (a local server) under a pinned http base: the
   *    request has to reach the new provider, so the base moves. This is
   *    the case the WebUI settings e2e exercised (fakeb on 127.0.0.1). */
  cst_models_load_json(
      cst_models_builtin_json(),
      "{\"providers\":{\"probe\":{\"api_base\":\"http://127.0.0.1:18099/v1\","
      "\"default_model\":\"probe-model\"}}}",
      NULL, 0);
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:9/v1");
  cfg.api_base_explicit = 1;
  apply(&cfg, "probe");
  EXPECT(strcmp(cfg.api_base, "http://127.0.0.1:18099/v1") == 0,
         "a switch between http providers moves the base");
  EXPECT(strcmp(cfg.model, "probe-model") == 0, "the preset model is used");

  /* 5. the model follows settings.json, not the preset, once one was picked
   *    for that provider (cst_settings_remember writes it) */
  apply(&cfg, "openai");
  EXPECT(strcmp(cfg.provider, "openai") == 0, "provider recorded");

  test_rmrf(root);
  if (nfail) {
    fprintf(stderr, "test_provider_switch: %d failed\n", nfail);
    return 1;
  }
  printf("test_provider_switch: OK\n");
  return 0;
}
