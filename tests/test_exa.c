#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

/* The Exa search key: where it is found, where it is stored, and what the
 * web_search tool says when it has no key at all. The live request is behind
 * HERMIT_TEST_EXA_LIVE=1 so `make check` never needs the network. */
#include "cst_agent.h"
#include "cst_exa.h"
#include "cst_tools.h"
#include "os_compat.h"

#include <stdarg.h>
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

static char *credentials_text(const char *cfgdir) {
  static char buf[4096];
  char path[1200];
  snprintf(path, sizeof(path), "%s/hermit/credentials", cfgdir);
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    buf[0] = 0;
    return buf;
  }
  size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
  fclose(fp);
  buf[n] = 0;
  return buf;
}

static ctl_tool_call_t mk(const char *name, ...) {
  ctl_tool_call_t c;
  memset(&c, 0, sizeof(c));
  snprintf(c.id, sizeof(c.id), "t");
  snprintf(c.name, sizeof(c.name), "%s", name);
  va_list ap;
  va_start(ap, name);
  const char *k;
  while ((k = va_arg(ap, const char *)) != NULL) {
    const char *v = va_arg(ap, const char *);
    ctl_arg_t *a = &c.args[c.nargs++];
    snprintf(a->key, sizeof(a->key), "%s", k);
    a->value = (char *)v;
    a->value_len = strlen(v);
  }
  va_end(ap);
  return c;
}

int main(void) {
  char dir[2048], cfg[2100];
  if (test_tmpdir(dir, sizeof(dir), "exa") != 0)
    return 1;
  if (chdir(dir) != 0)
    return 1;
  snprintf(cfg, sizeof(cfg), "%s/xdg", dir);
  if (os_mkdir_p(cfg, 0700) != 0)
    return 1;
  setenv("XDG_CONFIG_HOME", cfg, 1);
  /* The environment must not leak a real key into the offline assertions. */
  unsetenv("EXA_API_KEY");
  unsetenv("HERMIT_EXA_API_KEY");
  unsetenv("CST_EXA_API_KEY");

  char key[512];
  const char *from = NULL;

  EXPECT(cst_exa_key(key, sizeof(key), &from) != 0 && key[0] == 0,
         "no key configured yet");

  /* Environment fallback, in the order the resolver documents. */
  setenv("CST_EXA_API_KEY", "env-cst", 1);
  EXPECT(cst_exa_key(key, sizeof(key), &from) == 0 && strcmp(key, "env-cst") == 0 &&
             from && strcmp(from, "CST_EXA_API_KEY") == 0,
         "CST_ env accepted");
  setenv("HERMIT_EXA_API_KEY", "env-hermit", 1);
  EXPECT(cst_exa_key(key, sizeof(key), &from) == 0 &&
             strcmp(key, "env-hermit") == 0,
         "HERMIT_ env preferred over CST_");
  setenv("EXA_API_KEY", "env-plain", 1);
  EXPECT(cst_exa_key(key, sizeof(key), &from) == 0 &&
             strcmp(key, "env-plain") == 0 && strcmp(from, "EXA_API_KEY") == 0,
         "bare EXA_API_KEY preferred over both");
  unsetenv("EXA_API_KEY");
  unsetenv("HERMIT_EXA_API_KEY");
  unsetenv("CST_EXA_API_KEY");

  /* Saved key wins over the environment and is the only one written. */
  EXPECT(cst_exa_save_key("exa-saved-1") == 0, "save");
  setenv("EXA_API_KEY", "env-plain", 1);
  EXPECT(cst_exa_key(key, sizeof(key), &from) == 0 &&
             strcmp(key, "exa-saved-1") == 0 && strcmp(from, "saved") == 0,
         "saved key beats the environment");
  unsetenv("EXA_API_KEY");
  EXPECT(strstr(credentials_text(cfg), "exa.api_key=exa-saved-1") != NULL,
         "credentials line");
  /* A provider key in the same file must survive the rewrite. */
  EXPECT(cst_creds_save("deepseek", "sk-deepseek") == 0, "provider key");
  EXPECT(cst_exa_save_key("exa-saved-2") == 0, "save again");
  EXPECT(strstr(credentials_text(cfg), "deepseek.api_key=sk-deepseek") != NULL,
         "provider key kept");
  EXPECT(strstr(credentials_text(cfg), "exa.api_key=exa-saved-2") != NULL &&
             !strstr(credentials_text(cfg), "exa-saved-1"),
         "one exa line");

  /* clear removes only the exa line. */
  EXPECT(cst_exa_clear_key() == 0, "clear");
  EXPECT(!strstr(credentials_text(cfg), "exa.api_key="), "exa line gone");
  EXPECT(strstr(credentials_text(cfg), "deepseek.api_key=sk-deepseek") != NULL,
         "provider key still there");
  EXPECT(cst_exa_key(key, sizeof(key), &from) != 0, "no key after clear");
  EXPECT(cst_exa_clear_key() == 0, "clear is idempotent");

  /* Without a key and without a Kimi/DeepSeek provider, web_search names the
   * two ways to fix it instead of failing silently. */
  cst_agent_config_t acfg;
  memset(&acfg, 0, sizeof(acfg));
  snprintf(acfg.provider, sizeof(acfg.provider), "openai");
  cst_agent_t *ag = cst_agent_create(&acfg);
  cst_tool_ctx_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.workspace_root = dir;
  ctx.agent = ag;
  ctl_tool_call_t c = mk("web_search", "query", "exa test", NULL);
  cst_tool_result_t r;
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  EXPECT(r.exit_code == 1 && r.out && strstr(r.out, "/exa") &&
             strstr(r.out, "kimi"),
         "the error names both fixes");
  if (r.out && strstr(r.out, "exa-saved")) {
    fprintf(stderr, "FAIL: the error echoed the key\n");
    nfail++;
  }
  cst_tool_result_free(&r);

  /* Live check, opt-in: with a saved key the tool goes through Exa. */
  const char *live = getenv("HERMIT_TEST_EXA_LIVE");
  const char *live_key = getenv("HERMIT_TEST_EXA_KEY");
  if (live && live[0] == '1' && live_key && live_key[0]) {
    EXPECT(cst_exa_save_key(live_key) == 0, "save live key");
    memset(&r, 0, sizeof(r));
    cst_tool_run(&ctx, &c, &r);
    EXPECT(r.exit_code == 0 && r.out && strstr(r.out, "web search (exa)"),
           "live search answered");
    cst_tool_result_free(&r);
  }

  cst_agent_destroy(ag);
  if (nfail == 0)
    printf("test_exa: ok\n");
  return nfail ? 1 : 0;
}
