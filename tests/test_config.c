#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_agent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cst_test_util.h"
#ifdef _WIN32
#include <aclapi.h>
#include <sddl.h>
#endif

#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c);   \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static char g_dir[256];

static void write_file(const char *name, const char *text) {
  char path[512];
  snprintf(path, sizeof(path), "%s/cst-agent/%s", g_dir, name);
  FILE *fp = fopen(path, "wb");
  CHECK(fp);
  fputs(text, fp);
  fclose(fp);
}

static void test_creds(void) {
  char key[512];
  const char *from = NULL;
  CHECK(cst_creds_resolve("deepseek", key, sizeof(key), &from) != 0);

  /* legacy single-key file follows its api_base */
  write_file("credentials", "api_key=sk-legacy\n"
                            "api_base=https://api.minimax.cn/v1/\n");
  CHECK(cst_creds_load("minimax", key, sizeof(key)) == 0);
  CHECK(strcmp(key, "sk-legacy") == 0);
  CHECK(cst_creds_load("deepseek", key, sizeof(key)) != 0);
  write_file("credentials", "api_key=sk-old\n");
  CHECK(cst_creds_load("minimax", key, sizeof(key)) == 0);
  CHECK(cst_creds_load("openai", key, sizeof(key)) != 0);

  CHECK(cst_creds_save("deepseek", "sk-ds-1") == 0);
  CHECK(cst_creds_save("openai", "sk-oa") == 0);
  CHECK(cst_creds_save("deepseek", "sk-ds-2") == 0);
  CHECK(cst_creds_load("deepseek", key, sizeof(key)) == 0);
  CHECK(strcmp(key, "sk-ds-2") == 0);
  CHECK(cst_creds_load("openai", key, sizeof(key)) == 0);
  CHECK(strcmp(key, "sk-oa") == 0);
  CHECK(cst_creds_load("minimax", key, sizeof(key)) == 0); /* legacy kept */
  CHECK(strcmp(key, "sk-old") == 0);
  CHECK(cst_creds_save("deepseek", "bad\nkey") != 0);

  char path[512];
  snprintf(path, sizeof(path), "%s/cst-agent/credentials", g_dir);
#ifdef _WIN32
  {
    wchar_t *wp = os_utf8_to_wide(path);
    PSECURITY_DESCRIPTOR sd = NULL;
    LPWSTR s = NULL;
    CHECK(wp && GetNamedSecurityInfoW(wp, SE_FILE_OBJECT,
                                      LABEL_SECURITY_INFORMATION, NULL, NULL,
                                      NULL, NULL, &sd) == ERROR_SUCCESS);
    CHECK(ConvertSecurityDescriptorToStringSecurityDescriptorW(
        sd, SDDL_REVISION_1, LABEL_SECURITY_INFORMATION, &s, NULL));
    CHECK(wcsstr(s, L"NR") && wcsstr(s, L";ME)")); /* Low-IL cannot read */
    LocalFree(s);
    LocalFree(sd);
    free(wp);
  }
#else
  struct stat st;
  CHECK(stat(path, &st) == 0);
  CHECK((st.st_mode & 0077) == 0);
#endif

  CHECK(cst_creds_resolve("deepseek", key, sizeof(key), &from) == 0);
  CHECK(strcmp(from, "saved") == 0);
  setenv("MINIMAX_API_KEY", "sk-env", 1);
  unlink(path);
  CHECK(cst_creds_resolve("minimax", key, sizeof(key), &from) == 0);
  CHECK(strcmp(key, "sk-env") == 0 && strcmp(from, "MINIMAX_API_KEY") == 0);
  unsetenv("MINIMAX_API_KEY");

  /* Gemini: GEMINI_API_KEY is the documented variable, GOOGLE_API_KEY the
   * one a Google Cloud shell already exports. Both reach the same provider,
   * and the documented one wins when both are set. */
  setenv("GOOGLE_API_KEY", "sk-google", 1);
  unsetenv("GEMINI_API_KEY");
  CHECK(cst_creds_resolve("gemini", key, sizeof(key), &from) == 0);
  CHECK(strcmp(key, "sk-google") == 0 && strcmp(from, "GOOGLE_API_KEY") == 0);
  /* the alias follows the canonical provider name, not the typed one */
  CHECK(cst_creds_resolve("google", key, sizeof(key), NULL) == 0);
  CHECK(strcmp(key, "sk-google") == 0);
  setenv("GEMINI_API_KEY", "sk-gemini", 1);
  CHECK(cst_creds_resolve("gemini", key, sizeof(key), &from) == 0);
  CHECK(strcmp(key, "sk-gemini") == 0 && strcmp(from, "GEMINI_API_KEY") == 0);
  /* other providers are not affected by the Google variable */
  CHECK(cst_creds_resolve("deepseek", key, sizeof(key), NULL) != 0);
  unsetenv("GOOGLE_API_KEY");
  unsetenv("GEMINI_API_KEY");

#ifndef _WIN32
  /* WorkBuddy exported API key in ~/.bashrc: found even when the process
   * environment lacks it, and overridden by a real process env var. */
  {
    char old_home[1024];
    const char *h = getenv("HOME");
    snprintf(old_home, sizeof(old_home), "%s", h ? h : "");
    char bashrc[600];
    snprintf(bashrc, sizeof(bashrc), "%s/.bashrc", g_dir);
    FILE *fp = fopen(bashrc, "wb");
    CHECK(fp != NULL);
    fputs("[[ $- != *i* ]] && return\n"
          "# export WORKBUDDY_KEY=ck_commented\n"
          "export WORKBUDDY_KEY='ck_bashrc.secret'\n"
          "WORKBUDDY_KEY=\"ck_bashrc.last\"  # last wins\n",
          fp);
    fclose(fp);
    setenv("HOME", g_dir, 1);
    unsetenv("WORKBUDDY_KEY");
    unsetenv("HERMIT_WORKBUDDY_KEY");
    unsetenv("CST_WORKBUDDY_KEY");
    CHECK(cst_creds_resolve("workbuddy", key, sizeof(key), &from) == 0);
    CHECK(strcmp(key, "ck_bashrc.last") == 0);
    CHECK(from && strcmp(from, "WORKBUDDY_KEY") == 0);
    setenv("WORKBUDDY_KEY", "ck_from_env", 1);
    CHECK(cst_creds_resolve("workbuddy", key, sizeof(key), &from) == 0);
    CHECK(strcmp(key, "ck_from_env") == 0);
    unsetenv("WORKBUDDY_KEY");
    if (old_home[0])
      setenv("HOME", old_home, 1);
    else
      unsetenv("HOME");
    unlink(bashrc);
  }
#endif
}

static void test_settings(void) {
  cst_settings_t s;
  CHECK(cst_settings_load(&s) != 0);
  CHECK(cst_settings_model(&s, "deepseek") == NULL);

  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.provider, sizeof(cfg.provider), "deepseek");
  snprintf(cfg.model, sizeof(cfg.model), "deepseek-v4-pro");
  snprintf(cfg.effort, sizeof(cfg.effort), "high");
  CHECK(cst_settings_remember(&cfg) == 0);
  snprintf(cfg.provider, sizeof(cfg.provider), "openai");
  snprintf(cfg.model, sizeof(cfg.model), "gpt-5");
  snprintf(cfg.effort, sizeof(cfg.effort), "max");
  snprintf(cfg.mode, sizeof(cfg.mode), "general");
  CHECK(cst_settings_remember(&cfg) == 0);

  CHECK(cst_settings_load(&s) == 0);
  CHECK(strcmp(s.provider, "openai") == 0);
  CHECK(strcmp(s.effort, "max") == 0);
  CHECK(strcmp(s.mode, "general") == 0);
  CHECK(strcmp(cst_settings_model(&s, "deepseek"), "deepseek-v4-pro") == 0);
  CHECK(strcmp(cst_settings_model(&s, "openai"), "gpt-5") == 0);
  CHECK(s.nmodels == 2);

  write_file("settings.json", "{not json");
  CHECK(cst_settings_load(&s) != 0);
  CHECK(s.provider[0] == 0);
}

static void test_effort(void) {
  CHECK(cst_effort_valid("low") && cst_effort_valid("max"));
  CHECK(cst_effort_valid("none"));
  CHECK(cst_effort_valid("xhigh"));
  CHECK(!cst_effort_valid("ultra") && !cst_effort_valid(NULL));
  CHECK(strcmp(cst_effort_wire("deepseek", "deepseek-flash", "max"), "max") ==
        0);
  CHECK(strcmp(cst_effort_wire("openai", "o3-mini", "max"), "high") == 0);
  /* gpt-6 takes xhigh and max on the Responses wire, so max stays max */
  CHECK(strcmp(cst_effort_wire("openai", "gpt-6-luna", "max"), "max") == 0);
  CHECK(strcmp(cst_effort_wire("openai", "gpt-6-luna", "xhigh"), "xhigh") ==
        0);
  /* Kimi K3 has no xhigh */
  CHECK(strcmp(cst_effort_wire("kimi", "kimi-k3", "xhigh"), "high") == 0);
  CHECK(cst_effort_wire("openai", "gpt-4.1-mini", "high") == NULL);
  CHECK(cst_effort_wire("minimax", "MiniMax-M2.7", "high") == NULL);

  cst_message_t m = {0};
  m.role = CST_ROLE_USER;
  m.content = "hi";
  cst_llm_request_t req = {0};
  req.model = "deepseek-flash";
  req.msgs = &m;
  req.nmsgs = 1;
  char *body = cst_llm_build_body(&req);
  CHECK(body && !strstr(body, "reasoning_effort"));
  free(body);
  req.reasoning_effort = "high";
  body = cst_llm_build_body(&req);
  CHECK(body && strstr(body, "\"reasoning_effort\":\"high\""));
  free(body);

  /* TokenHub keeps the effort the user asked for until a 400 proves the
   * gateway will not take it; only then does the body carry "low".
   * (CHECK takes one argument, so the intent lives in the comments.) */
  req.api_base = "https://tokenhub.tencentmaas.com/v1";
  cst_llm_set_tokenhub_effort_low(0);
  body = cst_llm_build_body(&req);
  /* an unprobed gateway still gets the effort the user asked for */
  CHECK(body && strstr(body, "\"reasoning_effort\":\"high\""));
  /* a 400 on that gateway asks for the downgrade, exactly once */
  CHECK(cst_llm_effort_needs_downgrade(400, req.api_base, "high") == 1);
  free(body);
  /* already low: nothing to downgrade */
  CHECK(cst_llm_effort_needs_downgrade(400, req.api_base, "low") == 0);
  /* a rate limit is not an effort refusal */
  CHECK(cst_llm_effort_needs_downgrade(429, req.api_base, "high") == 0);
  /* other providers keep their effort */
  CHECK(cst_llm_effort_needs_downgrade(400, "https://api.deepseek.com/v1",
                                       "high") == 0);
  cst_llm_set_tokenhub_effort_low(1);
  body = cst_llm_build_body(&req);
  /* after the refusal the body carries low */
  CHECK(body && strstr(body, "\"reasoning_effort\":\"low\""));
  CHECK(cst_llm_effort_needs_downgrade(400, req.api_base, "high") == 0);
  CHECK(cst_llm_tokenhub_effort_low() == 1);
  free(body);
  cst_llm_set_tokenhub_effort_low(0);
  /* The 400 that asks for the Responses wire is recognised, and only that
   * one: an ordinary rejection must not switch the API. */
  CHECK(cst_llm_needs_responses(
            400, "http 400: Function tools with reasoning_effort are not "
                 "supported for gpt-6-luna in /v1/chat/completions. To use "
                 "function tools, use /v1/responses or set reasoning_effort "
                 "to 'none'.") == 1);
  CHECK(cst_llm_needs_responses(400, "http 400: model not found") == 0);
  CHECK(cst_llm_needs_responses(429, "use /v1/responses") == 0);
  CHECK(cst_llm_needs_responses(400, NULL) == 0);

  /* Gemini's levels: none/low/medium/high on every chat model, xhigh on the
   * newest, and no "max" anywhere (the endpoint answers 400 "Invalid
   * reasoning_effort: max"), so max is clamped to high on the wire. */
  CHECK(strcmp(cst_effort_wire("gemini", "gemini-3.6-flash", "max"), "high") ==
        0);
  CHECK(strcmp(cst_effort_wire("gemini", "gemini-3.6-flash", "high"), "high") ==
        0);
  CHECK(strcmp(cst_effort_wire("gemini", "gemini-3.6-flash", "xhigh"),
               "xhigh") == 0);
  CHECK(strcmp(cst_effort_wire("gemini", "gemini-3.6-flash", "none"),
               "none") == 0);
  /* the models that stop at high refuse xhigh with this 400 */
  CHECK(cst_llm_effort_needs_clamp_high(
            400, "Thinking level XHIGH is not supported for this model. "
                 "Please retry with other thinking level.",
            "xhigh") == 1);
  /* only xhigh: any lower level is not the case this handles */
  CHECK(cst_llm_effort_needs_clamp_high(
            400, "Thinking level XHIGH is not supported for this model.",
            "high") == 0);
  /* another 400 on the same model keeps its own path */
  CHECK(cst_llm_effort_needs_clamp_high(400, "model not found", "xhigh") == 0);
  CHECK(cst_llm_effort_needs_clamp_high(429,
                                        "Thinking level XHIGH is not "
                                        "supported for this model.",
                                        "xhigh") == 0);
  CHECK(cst_llm_effort_needs_clamp_high(400, NULL, "xhigh") == 0);
}

static void test_mode(void) {
  CHECK(cst_mode_valid("coding") && cst_mode_valid("general") &&
        cst_mode_valid("math"));
  CHECK(!cst_mode_valid("code") && !cst_mode_valid(NULL));
  CHECK(!cst_mode_valid(""));
  CHECK(strcmp(cst_mode_name("general"), "general") == 0);
  CHECK(strcmp(cst_mode_name("math"), "math") == 0);
  CHECK(strcmp(cst_mode_name(NULL), CST_DEFAULT_MODE) == 0);
  CHECK(strcmp(cst_mode_name("nonsense"), "coding") == 0);

  CHECK(cst_settings_remember_mode("math") == 0);
  cst_settings_t sm;
  CHECK(cst_settings_load(&sm) == 0);
  CHECK(strcmp(sm.mode, "math") == 0);
  CHECK(cst_settings_remember_mode("general") == 0);
  cst_settings_t s;
  CHECK(cst_settings_load(&s) == 0);
  CHECK(strcmp(s.mode, "general") == 0);
  /* an unknown value is recorded as the default, not as itself */
  CHECK(cst_settings_remember_mode("junk") == 0);
  CHECK(cst_settings_load(&s) == 0);
  CHECK(strcmp(s.mode, "coding") == 0);
}

int main(void) {
  CHECK(test_tmpdir(g_dir, sizeof(g_dir), "cst-config") == 0);
  setenv("XDG_CONFIG_HOME", g_dir, 1);
  unsetenv("DEEPSEEK_API_KEY");
  unsetenv("MINIMAX_API_KEY");
  unsetenv("OPENAI_API_KEY");
  char sub[300];
  snprintf(sub, sizeof(sub), "%s/cst-agent", g_dir);
  CHECK(test_mkdir(sub, 0755) == 0);

  test_creds();
  test_settings();
  test_effort();
  test_mode();

  CHECK(test_rmrf(g_dir) == 0);
  printf("test_config: OK\n");
  return 0;
}
