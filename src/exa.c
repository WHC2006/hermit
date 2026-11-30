#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

/* Exa neural search. Everything network-facing lives here so the tool file
 * (tools/web.c) keeps to argument handling and formatting. */

#include "cst_exa.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <curl/curl.h>

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_util.h"
#include "os_compat.h"

#define EXA_ENDPOINT "https://api.exa.ai/search"
#define EXA_BODY_MAX (8 * 1024 * 1024)
#define EXA_DEFAULT_TEXT 2400
#define EXA_HIGHLIGHT_MAX 700

static size_t on_data(char *p, size_t sz, size_t n, void *ud) {
  cst_buf_t *b = ud;
  size_t len = sz * n;
  if (b->len + len > EXA_BODY_MAX)
    return 0; /* abort: an answer this large is not a search result list */
  cst_buf_append(b, p, len);
  return len;
}

/* POST body with the key in x-api-key (Exa's own header; no OAuth). */
static int exa_post(const char *key, const char *body, cst_buf_t *out,
                    long *http, char *err, size_t err_sz) {
  CURL *curl = curl_easy_init();
  if (!curl) {
    snprintf(err, err_sz, "curl init failed");
    return -1;
  }
  char auth[600];
  snprintf(auth, sizeof(auth), "x-api-key: %s", key);
  struct curl_slist *hdrs = NULL;
  hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
  hdrs = curl_slist_append(hdrs, "Accept: application/json");
  hdrs = curl_slist_append(hdrs, auth);
  char errbuf[CURL_ERROR_SIZE];
  errbuf[0] = 0;
  cst_curl_apply_ca(curl);
  curl_easy_setopt(curl, CURLOPT_URL, EXA_ENDPOINT);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "hermit/1.0 (+exa)");
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_data);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
  CURLcode rc = curl_easy_perform(curl);
  *http = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, http);
  curl_slist_free_all(hdrs);
  curl_easy_cleanup(curl);
  memset(auth, 0, sizeof(auth));
  if (rc != CURLE_OK) {
    snprintf(err, err_sz, "%s", errbuf[0] ? errbuf : curl_easy_strerror(rc));
    return -1;
  }
  return 0;
}

/* Exa reports failures as {"error": "..."} or {"message": "..."}. */
static void exa_error_text(const cst_buf_t *raw, long http, char *err,
                           size_t err_sz) {
  cJSON *j = cJSON_Parse(raw->buf ? raw->buf : "");
  const char *keys[] = {"error", "message", "detail"};
  const char *msg = NULL;
  for (size_t i = 0; j && i < sizeof(keys) / sizeof(keys[0]); i++) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, keys[i]);
    if (cJSON_IsString(v)) {
      msg = v->valuestring;
      break;
    }
    /* {"error": {"message": ...}} */
    const cJSON *m = cJSON_GetObjectItemCaseSensitive(v, "message");
    if (cJSON_IsString(m)) {
      msg = m->valuestring;
      break;
    }
  }
  if (msg)
    snprintf(err, err_sz, "HTTP %ld: %.200s", http, msg);
  else
    snprintf(err, err_sz, "HTTP %ld: %.160s", http,
             raw->buf && raw->buf[0] ? raw->buf : "no response");
  cJSON_Delete(j);
}

static char *exa_body(const char *query, long count, int with_text) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  cJSON_AddStringToObject(o, "query", query);
  cJSON_AddNumberToObject(o, "numResults", (double)(count > 0 ? count : 5));
  cJSON_AddStringToObject(o, "type", "auto");
  cJSON *contents = cJSON_AddObjectToObject(o, "contents");
  /* Highlights are the compact default: a couple of sentences per hit that
   * say why the page matched. include_content asks for page text instead. */
  if (with_text) {
    cJSON *text = cJSON_AddObjectToObject(contents, "text");
    cJSON_AddNumberToObject(text, "maxCharacters", EXA_DEFAULT_TEXT);
  } else {
    cJSON *hl = cJSON_AddObjectToObject(contents, "highlights");
    cJSON_AddNumberToObject(hl, "numSentences", 3);
  }
  char *s = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  return s;
}

/* First string member of obj among keys, or NULL. */
static const char *str_item(const cJSON *obj, const char *key) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
  return cJSON_IsString(v) ? v->valuestring : NULL;
}

int cst_exa_search(const char *key, const char *query, long count,
                   int with_text, cst_buf_t *out, char *err, size_t err_sz) {
  if (!key || !key[0] || !query || !query[0] || !out) {
    snprintf(err, err_sz, "missing key or query");
    return -1;
  }
  char *body = exa_body(query, count, with_text);
  if (!body) {
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  cst_buf_t raw = {0};
  long http = 0;
  int rc = exa_post(key, body, &raw, &http, err, err_sz);
  free(body);
  if (rc != 0) {
    cst_buf_free(&raw);
    return -1;
  }
  if (http >= 400) {
    exa_error_text(&raw, http, err, err_sz);
    cst_buf_free(&raw);
    return -1;
  }
  cJSON *doc = cJSON_Parse(raw.buf ? raw.buf : "");
  cst_buf_free(&raw);
  if (!doc) {
    snprintf(err, err_sz, "response was not JSON");
    return -1;
  }
  const cJSON *arr = cJSON_GetObjectItemCaseSensitive(doc, "results");
  if (!cJSON_IsArray(arr)) {
    cJSON_Delete(doc);
    snprintf(err, err_sz, "response had no results list");
    return -1;
  }
  int n = cJSON_GetArraySize(arr);
  cst_buf_printf(out, "web search (exa): %d result%s\n", n, n == 1 ? "" : "s");
  for (int i = 0; i < n; i++) {
    const cJSON *it = cJSON_GetArrayItem(arr, i);
    const char *url = str_item(it, "url");
    const char *title = str_item(it, "title");
    const char *author = str_item(it, "author");
    const char *pub = str_item(it, "publishedDate");
    cst_buf_printf(out, "\n[%d] %s\n%s\n", i + 1, title ? title : "(untitled)",
                   url ? url : "");
    if (author || pub)
      cst_buf_printf(out, "%s%s%s\n", author ? author : "",
                     author && pub ? " · " : "", pub ? pub : "");
    /* Same field on both shapes; Exa returns highlights as an array. */
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(it, "text");
    if (cJSON_IsString(text) && text->valuestring[0]) {
      cst_buf_puts(out, text->valuestring);
      if (text->valuestring[strlen(text->valuestring) - 1] != '\n')
        cst_buf_puts(out, "\n");
      continue;
    }
    const cJSON *hl = cJSON_GetObjectItemCaseSensitive(it, "highlights");
    const cJSON *h = NULL;
    cJSON_ArrayForEach(h, hl) {
      if (cJSON_IsString(h) && h->valuestring[0]) {
        const char *s = h->valuestring;
        while (*s == ' ' || *s == '\n')
          s++;
        /* Exa sometimes hands back a whole page section as one highlight; keep
         * the head so ten results cannot eat the whole context window. */
        size_t n = strlen(s);
        size_t keep = n > EXA_HIGHLIGHT_MAX ? cst_utf8_floor(s, EXA_HIGHLIGHT_MAX)
                                            : n;
        cst_buf_printf(out, "- %.*s%s\n", (int)keep, s,
                       keep < n ? " …" : "");
      }
    }
  }
  cJSON_Delete(doc);
  return 0;
}

int cst_exa_verify(const char *key, char *err, size_t err_sz) {
  cst_buf_t out = {0};
  int rc = cst_exa_search(key, "test", 1, 0, &out, err, err_sz);
  cst_buf_free(&out);
  return rc;
}

int cst_exa_key(char *out, size_t out_sz, const char **from) {
  if (from)
    *from = NULL;
  if (!out || out_sz < 2)
    return -1;
  out[0] = 0;
  if (cst_creds_load("exa", out, out_sz) == 0 && out[0]) {
    if (from)
      *from = "saved";
    return 0;
  }
  static const char *const NAMES[] = {"EXA_API_KEY", "HERMIT_EXA_API_KEY",
                                      "CST_EXA_API_KEY"};
  for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
    const char *v = getenv(NAMES[i]);
    if (v && v[0]) {
      snprintf(out, out_sz, "%s", v);
      if (from)
        *from = NAMES[i];
      return 0;
    }
  }
  out[0] = 0;
  return -1;
}

int cst_exa_save_key(const char *key) { return cst_creds_save("exa", key); }

int cst_exa_clear_key(void) {
  char dir[OS_PATH_MAX], path[OS_PATH_MAX], tmp[OS_PATH_MAX + 8];
  if (os_config_dir(dir, sizeof(dir)) != 0 ||
      os_path_join(path, sizeof(path), dir, "credentials") != 0)
    return -1;
  FILE *in = fopen(path, "rb");
  if (!in)
    return 0; /* nothing saved */
  if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
    fclose(in);
    return -1;
  }
  FILE *out = fopen(tmp, "wb");
  if (!out) {
    fclose(in);
    return -1;
  }
  char line[1024];
  int dropped = 0;
  while (fgets(line, sizeof(line), in)) {
    if (strncmp(line, "exa.api_key=", 12) == 0) {
      dropped = 1;
      continue;
    }
    fputs(line, out);
  }
  fclose(in);
  if (fclose(out) != 0) {
    remove(tmp);
    return -1;
  }
  if (os_rename_replace(tmp, path) != 0) {
    remove(tmp);
    return -1;
  }
  (void)os_chmod_private(path);
  return dropped ? 0 : 0;
}
