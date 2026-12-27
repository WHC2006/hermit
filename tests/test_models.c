#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_agent.h"
#include "cst_models.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CST_TEST_SOCKETS
#include "cst_test_util.h"

#include <pthread.h>

#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c);   \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

/* One canned HTTP response per accepted connection. */
static const char *g_responses[8];
static int g_nresp;
static test_sock_t g_listen = TEST_BAD_SOCK;
static char g_request[4096];

static void *serve(void *arg) {
  (void)arg;
  for (int i = 0; i < g_nresp; i++) {
    test_sock_t c = accept(g_listen, NULL, NULL);
    if (c == TEST_BAD_SOCK)
      return NULL;
    long n = recv(c, g_request, sizeof(g_request) - 1, 0);
    g_request[n > 0 ? n : 0] = 0;
    const char *r = g_responses[i];
    long off = 0, len = (long)strlen(r);
    while (off < len) {
      long w = send(c, r + off, (int)(len - off), 0);
      if (w <= 0)
        break;
      off += w;
    }
    test_sock_close(c);
  }
  return NULL;
}

static int start_server(void) {
  test_sock_init();
  g_listen = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(g_listen != TEST_BAD_SOCK);
#ifndef _WIN32
  int one = 1;
  setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(bind(g_listen, (struct sockaddr *)&a, sizeof(a)) == 0);
  CHECK(listen(g_listen, 8) == 0);
  socklen_t al = sizeof(a);
  CHECK(getsockname(g_listen, (struct sockaddr *)&a, &al) == 0);
  return ntohs(a.sin_port);
}

#define RESP(status, body)                                                     \
  "HTTP/1.1 " status "\r\nContent-Type: application/json\r\n"                  \
  "Connection: close\r\n\r\n" body

int main(void) {
  char cfgdir[1024];
  CHECK(test_tmpdir(cfgdir, sizeof(cfgdir), "cst-models-cfg") == 0);
  setenv("XDG_CONFIG_HOME", cfgdir, 1); /* ignore a real models-cache */
  const cst_provider_t *tr = cst_provider_find("teamorouter");
  CHECK(tr && strcmp(tr->api_base, "https://api.teamorouter.com/v1") == 0);
  CHECK(tr->model[0] == 0); /* picked from GET /models */
  CHECK(cst_model_context_tokens("anthropic/claude-sonnet-4") == 200000);
  CHECK(cst_model_context_tokens("deepseek-flash") == 1000000);
  CHECK(cst_model_context_tokens("deepseek/deepseek-v4-pro") == 1000000);
  CHECK(cst_model_context_tokens("google/gemini-2.5-pro") == 1048576);
  CHECK(cst_model_context_tokens("unknown-model") == 128000);

  cst_model_caps_t caps;
  cst_model_caps("deepseek", "https://api.deepseek.com/v1", "deepseek-flash",
                 &caps);
  CHECK(caps.reasoning_passback && caps.prefix_completion);
  CHECK(caps.cache_style == CST_CACHE_AUTO);
  cst_model_caps("teamorouter", "https://api.teamorouter.com/v1",
                 "deepseek-flash", &caps);
  CHECK(!caps.reasoning_passback && !caps.prefix_completion);
  cst_model_caps("teamorouter", NULL, "anthropic/claude-sonnet-4", &caps);
  CHECK(caps.cache_style == CST_CACHE_ANTHROPIC);
  cst_model_caps("openai", NULL, "gpt-4.1", &caps);
  CHECK(caps.cache_style == CST_CACHE_OPENAI);
  cst_model_caps("openai", NULL, "o3-mini", &caps);
  CHECK(caps.cache_style == CST_CACHE_OPENAI);
  cst_model_caps("minimax", NULL, "MiniMax-M2", &caps);
  CHECK(caps.cache_style == CST_CACHE_AUTO);

  /* Beijing time: Thu 10:00 peak, Thu 13:00 and Sat 10:00 off-peak */
  CHECK(cst_price_is_peak((time_t)1791424800));
  CHECK(!cst_price_is_peak((time_t)1791435600));
  CHECK(!cst_price_is_peak((time_t)1791597600));
  cst_price_t pr;
  CHECK(cst_model_price("deepseek-flash", &pr) == 0);
  CHECK(pr.offpeak_half && pr.hit < pr.miss);
  double peak = cst_price_cost(&pr, 1000000, 1000000, 0, 1000000,
                               (time_t)1791424800);
  CHECK(peak > 9.99 && peak < 10.05); /* 2 + 0.04 + 8 */
  double off = cst_price_cost(&pr, 1000000, 1000000, 0, 1000000,
                              (time_t)1791435600);
  CHECK(off > peak / 2 - 0.001 && off < peak / 2 + 0.001);
  CHECK(cst_model_price("anthropic/claude-sonnet-4", &pr) == 0);
  CHECK(pr.write > pr.miss && strcmp(pr.currency, "$") == 0);
  CHECK(cst_model_price("MiniMax-M2", &pr) != 0);

  g_responses[0] = RESP("200 OK", "{\"object\":\"list\",\"data\":["
                                  "{\"id\":\"deepseek-flash\"},"
                                  "{\"id\":\"deepseek-v4-pro\"},"
                                  "{\"id\":\"deepseek-flash\"}]}");
  g_responses[1] = RESP("401 Unauthorized", "{\"error\":\"bad key\"}");
  g_responses[2] = RESP("200 OK", "<html>not json</html>");
  g_responses[3] = RESP("200 OK", "{\"models\":[{\"name\":\"m1\"},"
                                  "{\"name\":\"m2\"}]}");
  g_responses[4] = RESP("500 Internal Server Error", "{}");
  /* OpenRouter-style metadata; prices are USD per token, as strings */
  g_responses[5] = RESP(
      "200 OK",
      "{\"data\":[{\"id\":\"anthropic/claude-sonnet-4\","
      "\"context_length\":1000000,"
      "\"architecture\":{\"input_modalities\":[\"text\",\"image\"]},"
      "\"pricing\":{\"prompt\":\"0.000003\",\"completion\":\"0.000015\","
      "\"input_cache_read\":\"0.0000003\"}},"
      "{\"id\":\"old/text-model\","
      "\"architecture\":{\"modality\":\"text->text\"},"
      "\"pricing\":{\"prompt\":\"-1\",\"completion\":\"-1\"}},"
      "{\"id\":\"vllm-model\",\"max_model_len\":32768,"
      "\"modalities\":{\"input\":[\"text\"]}},"
      "{\"id\":\"plain\"}]}");
  /* TokenHub-style: status + non-chat ids */
  g_responses[6] = RESP(
      "200 OK",
      "{\"object\":\"list\",\"data\":["
      "{\"id\":\"hy3\",\"status\":\"online\"},"
      "{\"id\":\"gone\",\"status\":\"offline\"},"
      "{\"id\":\"text-embedding-v1\",\"status\":\"online\"},"
      "{\"id\":\"deepseek-v4-pro\",\"status\":\"pre-offline\"}]}");
  /* Gemini-style: "models/" prefix + half the list is not a chat model */
  g_responses[7] = RESP(
      "200 OK",
      "{\"object\":\"list\",\"data\":["
      "{\"id\":\"models/gemini-3.6-flash\"},"
      "{\"id\":\"models/gemini-3.8-flash-tts\"},"
      "{\"id\":\"models/gemini-3.1-flash-image-preview\"},"
      "{\"id\":\"models/lyria-3-clip-preview\"},"
      "{\"id\":\"models/gemini-flash-lite-latest\"}]}");
  g_nresp = 8;
  int port = start_server();
  pthread_t th;
  CHECK(pthread_create(&th, NULL, serve, NULL) == 0);

  char base[64];
  snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1/", port);
  char ids[8][128], err[256];

  /* data[].id, duplicates folded, trailing slash on the base */
  int n = cst_llm_list_models(base, "sk-test", ids, 8, err, sizeof(err));
  CHECK(n == 2);
  CHECK(strcmp(ids[0], "deepseek-flash") == 0);
  CHECK(strcmp(ids[1], "deepseek-v4-pro") == 0);
  CHECK(strncmp(g_request, "GET /v1/models ", 15) == 0);
  CHECK(strstr(g_request, "Authorization: Bearer sk-test") != NULL);

  n = cst_llm_list_models(base, "sk-bad", ids, 8, err, sizeof(err));
  CHECK(n == CST_MODELS_AUTH);
  CHECK(strstr(err, "401") != NULL);

  n = cst_llm_list_models(base, "sk-test", ids, 8, err, sizeof(err));
  CHECK(n == -1);
  CHECK(err[0]);

  n = cst_llm_list_models(base, "sk-test", ids, 8, err, sizeof(err));
  CHECK(n == 2 && strcmp(ids[1], "m2") == 0);

  n = cst_llm_list_models(base, "sk-test", ids, 8, err, sizeof(err));
  CHECK(n == -1 && strstr(err, "500") != NULL);

  cst_model_meta_t meta[8];
  n = cst_llm_list_models_meta(base, "sk-test", meta, 8, err, sizeof(err));
  CHECK(n == 4);
  CHECK(meta[0].context == 1000000 && meta[0].vision == 1);
  CHECK(meta[0].has_price && meta[0].miss > 2.99 && meta[0].miss < 3.01 &&
        meta[0].out > 14.99 && meta[0].out < 15.01 && meta[0].hit < 0.31 &&
        meta[0].write == meta[0].miss);
  CHECK(meta[1].vision == 0 && !meta[1].has_price && meta[1].context == 0);
  CHECK(meta[2].context == 32768 && meta[2].vision == 0);
  CHECK(meta[3].vision == -1 && meta[3].context == 0 && !meta[3].has_price);

  n = cst_llm_list_models(base, "sk-test", ids, 8, err, sizeof(err));
  CHECK(n == 2);
  CHECK(strcmp(ids[0], "hy3") == 0);
  CHECK(strcmp(ids[1], "deepseek-v4-pro") == 0);

  /* Gemini: the "models/" prefix is dropped and TTS / image / music are
   * skipped, so the picker shows ids the chat endpoint actually answers. */
  n = cst_llm_list_models(base, "sk-test", ids, 8, err, sizeof(err));
  CHECK(n == 2);
  CHECK(strcmp(ids[0], "gemini-3.6-flash") == 0);
  CHECK(strcmp(ids[1], "gemini-flash-lite-latest") == 0);

  pthread_join(th, NULL);
  test_sock_close(g_listen);

  /* nothing listening: network error, not an auth failure */
  n = cst_llm_list_models(base, "sk-test", ids, 8, err, sizeof(err));
  CHECK(n == -1);

  /* --- WorkBuddy live catalog probe via /v3/config ----------------------- */
  const cst_provider_t *wb = cst_provider_find("workbuddy");
  CHECK(wb != NULL);
  char fb[32][128];
  int nfb = cst_provider_models(wb, fb, 32);
  CHECK(nfb == 26); /* hardcoded fallback snapshot */
  int has_def = 0;
  for (int i = 0; i < nfb; i++)
    if (strcmp(fb[i], wb->model) == 0)
      has_def = 1;
  CHECK(has_def);

  g_responses[0] = RESP("200 OK",
      "{\"code\":0,\"data\":{"
      "\"models\":["
      "{\"id\":\"m-a\",\"contextWindow\":128000,\"supportsImages\":false},"
      "{\"id\":\"m-b\",\"maxInputTokens\":200000,\"supportsImages\":true},"
      "{\"id\":\"extra-tool\",\"supportsToolCall\":true},"
      "{\"id\":\"hunyuan-image-alpha\",\"tags\":[\"text-to-image\"]}],"
      "\"agents\":["
      "{\"name\":\"craft\",\"models\":[\"m-x\"]},"
      "{\"name\":\"cli\",\"models\":[\"m-b\",\"m-a\",\"unknown-id\",\"m-b\"]}]}}");
  g_responses[1] = RESP("401 Unauthorized", "{\"error\":\"bad key\"}");
  /* No `cli` agent: filter data.models down to chat/tool entries. */
  g_responses[2] = RESP("200 OK",
      "{\"code\":0,\"data\":{"
      "\"models\":["
      "{\"id\":\"t1\",\"supportsToolCall\":true,\"maxInputTokens\":64000},"
      "{\"id\":\"t2\",\"supportsToolCall\":false},"
      "{\"id\":\"img1\",\"supportsToolCall\":true,\"tags\":[\"text-to-image\"]},"
      "{\"id\":\"codewise-jump\",\"supportsToolCall\":true}],"
      "\"agents\":[]}}");
  g_responses[3] = RESP("500 Internal Server Error", "{}");
  g_responses[4] = RESP("200 OK", "{\"data\":[{\"id\":\"proxy-m1\"}]}");
  g_responses[5] = RESP("500 Internal Server Error", "{}");
  g_responses[6] = RESP("500 Internal Server Error", "{}");
  g_nresp = 7;
  int wb_port = start_server();
  pthread_t wb_th;
  CHECK(pthread_create(&wb_th, NULL, serve, NULL) == 0);

  char wb_base[64];
  snprintf(wb_base, sizeof(wb_base), "http://127.0.0.1:%d/v2", wb_port);
  cst_model_meta_t wmeta[8];
  n = cst_llm_list_models_meta(wb_base, "ck-test", wmeta, 8, err, sizeof(err));
  CHECK(n == 3);
  CHECK(strcmp(wmeta[0].id, "m-b") == 0 && wmeta[0].context == 200000 &&
        wmeta[0].vision == 1);
  CHECK(strcmp(wmeta[1].id, "m-a") == 0 && wmeta[1].context == 128000 &&
        wmeta[1].vision == 0);
  CHECK(strcmp(wmeta[2].id, "unknown-id") == 0 && wmeta[2].vision == -1);
  CHECK(strncmp(g_request, "GET /v3/config ", 15) == 0);
  CHECK(strstr(g_request, "Authorization: Bearer ck-test") != NULL);
  CHECK(strstr(g_request, "User-Agent: WorkBuddy/") != NULL &&
        strstr(g_request, "CLI/") != NULL);

  /* Auth rejection is reported as such without trying GET /models. */
  n = cst_llm_list_models(wb_base, "ck-bad", ids, 8, err, sizeof(err));
  CHECK(n == CST_MODELS_AUTH);

  /* Missing cli agent: filter data.models by tool support / media tags. */
  n = cst_llm_list_models_meta(wb_base, "ck-test", wmeta, 8, err, sizeof(err));
  CHECK(n == 1 && strcmp(wmeta[0].id, "t1") == 0 && wmeta[0].context == 64000);

  /* A custom /v2 proxy that does not serve /v3/config falls back to /models. */
  n = cst_llm_list_models(wb_base, "ck-test", ids, 8, err, sizeof(err));
  CHECK(n == 1 && strcmp(ids[0], "proxy-m1") == 0);
  CHECK(strncmp(g_request, "GET /v2/models ", 15) == 0);

  /* Probed list saved to cache overrides model metadata for lookups. */
  CHECK(cst_models_cache_save("workbuddy", "https://www.workbuddy.cn/v2",
                              wmeta, 1) == 0);
  cst_model_meta_t loaded[4];
  long age = -1;
  int nc = cst_models_cache_load("workbuddy", loaded, 4, &age);
  CHECK(nc == 1 && strcmp(loaded[0].id, "t1") == 0 && age >= 0 && age < 60);
  cst_model_info_t mi;
  cst_model_info("workbuddy", "t1", &mi);
  CHECK(mi.context == 64000);

  /* Both endpoints failing -> error (caller uses built-in fallback list). */
  n = cst_llm_list_models(wb_base, "ck-test", ids, 8, err, sizeof(err));
  CHECK(n == -1 && err[0]);

  pthread_join(wb_th, NULL);
  test_sock_close(g_listen);

  test_rmrf(cfgdir);
  puts("test_models: ok");
  return 0;
}
