/* i18n string table completeness, language switching, locale auto-detection,
 * env override, and settings.json "lang" persistence. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "cst_agent.h"
#include "cst_i18n.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
#include "os_compat.h"

#define CHECK(c)                                                              \
  do {                                                                        \
    if (!(c)) {                                                               \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);            \
      return 1;                                                               \
    }                                                                         \
  } while (0)

int main(void) {
  /* 1. Every string key must be non-empty in both languages. */
  for (int i = 0; i < CST_STR_COUNT; i++) {
    const char *en = cst_tr_lang(CST_LANG_EN, (cst_str_t)i);
    const char *zh = cst_tr_lang(CST_LANG_ZH, (cst_str_t)i);
    CHECK(en && en[0] && strcmp(en, "?") != 0);
    CHECK(zh && zh[0] && strcmp(zh, "?") != 0);
  }

  /* 2. Explicit switching. */
  CHECK(cst_i18n_set("zh") == 0);
  CHECK(cst_i18n_active() == CST_LANG_ZH);
  CHECK(strcmp(cst_tr(CST_STR_NEW_SESSION), "新会话") == 0);
  CHECK(strcmp(cst_tr(CST_STR_PLAN), "Plan") == 0); /* product label kept */
  char fmt[256];
  cst_trf(CST_STR_NO_API_KEY_FMT, fmt, sizeof(fmt), "openai");
  CHECK(strstr(fmt, "openai") != NULL);

  CHECK(cst_i18n_set("EN") == 0);
  CHECK(cst_i18n_active() == CST_LANG_EN);
  CHECK(strcmp(cst_tr(CST_STR_NEW_SESSION), "New session") == 0);
  CHECK(cst_i18n_set("klingon") == -1);
  CHECK(cst_i18n_active() == CST_LANG_EN); /* unchanged on invalid input */

  /* 3. Auto locale resolution. */
  setenv("LC_ALL", "zh_CN.UTF-8", 1);
  CHECK(cst_i18n_set("auto") == 0);
  CHECK(cst_i18n_active() == CST_LANG_ZH);
  setenv("LC_ALL", "en_US.UTF-8", 1);
  CHECK(cst_i18n_set("auto") == 0);
  CHECK(cst_i18n_active() == CST_LANG_EN);
  setenv("LC_ALL", "C.UTF-8", 1);
  CHECK(cst_i18n_set("auto") == 0);
  CHECK(cst_i18n_active() == CST_LANG_EN);

  /* 4. Env override beats saved settings. */
  setenv("HERMIT_LANG", "en", 1);
  cst_i18n_init("zh");
  CHECK(cst_i18n_active() == CST_LANG_EN);
  unsetenv("HERMIT_LANG");
  unsetenv("CST_LANG");
  cst_i18n_init("zh");
  CHECK(cst_i18n_active() == CST_LANG_ZH);

  /* 5. settings.json round-trip, isolated from the real user config. */
  char tmp[256];
  snprintf(tmp, sizeof(tmp), "/tmp/hermit-i18n-test-%d", (int)getpid());
  os_mkdir_p(tmp, 0700);
  setenv("XDG_CONFIG_HOME", tmp, 1);
  setenv("HOME", tmp, 1);
  CHECK(cst_settings_remember_lang("zh") == 0);
  cst_settings_t s;
  CHECK(cst_settings_load(&s) == 0);
  CHECK(strcmp(s.lang, "zh") == 0);
  CHECK(cst_settings_remember_lang("auto") == 0);
  CHECK(cst_settings_load(&s) == 0);
  CHECK(s.lang[0] == 0);

  printf("test_i18n: OK (%d keys in en + zh)\n", CST_STR_COUNT);
  return 0;
}
