#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_tools.h"
#include "cst_util.h"
#include "os_compat.h"
#include "cst_hermit_glyph.h"
#include "cst_llm_retry.h"
#include "llm_internal.h"

#include <ctype.h>
#include <curl/curl.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#define ERRBODY_MAX 4096
#define LLM_MAX_RETRIES 3

static int api_host_has(const char *base, const char *needle) {
  return base && needle && strstr(base, needle) != NULL;
}

static int is_kimi_api(const char *base) {
  return api_host_has(base, "api.moonshot.ai") ||
         api_host_has(base, "api.moonshot.cn") ||
         api_host_has(base, "api.kimi.ai") ||
         api_host_has(base, "api.kimi.com");
}

/* TokenHub (Tencent MaaS gateway) rejects reasoning_effort medium/high with
 * an opaque HTTP 400 ("rejected by an internal MaaS component") while low
 * works; its default (no field) also lets some models think unbounded until
 * the stream dies.
 *
 * The gateway is probed rather than assumed: sending `low` unconditionally
 * would pin every TokenHub session to its shallowest reasoning, and that is
 * exactly the setting a math or refactor turn needs most. The first 400 from
 * this host downgrades the process and remembers it; if the gateway ever
 * starts accepting the higher levels, the first request uses them again. */
static int is_tokenhub_api(const char *base) {
  return api_host_has(base, "tokenhub.tencentmaas.com");
}

static atomic_int g_tokenhub_low;

int cst_llm_tokenhub_effort_low(void) { return atomic_load(&g_tokenhub_low); }

void cst_llm_set_tokenhub_effort_low(int on) {
  atomic_store(&g_tokenhub_low, on ? 1 : 0);
}

int cst_llm_effort_needs_downgrade(long http, const char *api_base,
                                   const char *effort) {
  if (http != 400 || !is_tokenhub_api(api_base))
    return 0;
  if (!effort || !effort[0] || strcmp(effort, "low") == 0)
    return 0;
  return !cst_llm_tokenhub_effort_low();
}

/* Gemini's thinking levels are per model: the newest take xhigh, the rest
 * stop at high and refuse the request with
 *   400 "Thinking level XHIGH is not supported for this model.
 *        Please retry with other thinking level."
 * Retrying at high keeps the deepest level this model does accept; dropping
 * the field entirely would fall back to whatever the model thinks by
 * default, which is not what an explicit xhigh asked for. */
int cst_llm_effort_needs_clamp_high(long http, const char *error,
                                    const char *effort) {
  if (http != 400 || !error || !error[0])
    return 0;
  if (!effort || strcmp(effort, "xhigh") != 0)
    return 0;
  char low[600];
  size_t i = 0;
  for (; error[i] && i + 1 < sizeof(low); i++)
    low[i] = (char)tolower((unsigned char)error[i]);
  low[i] = 0;
  return strstr(low, "thinking level") && strstr(low, "not supported");
}

/* The 400 OpenAI sends when a reasoning model is asked for function tools on
 * /chat/completions with an effort level:
 *   "Function tools with reasoning_effort are not supported for gpt-6-luna in
 *    /v1/chat/completions. To use function tools, use /v1/responses or set
 *    reasoning_effort to 'none'."
 * Retrying on /responses keeps both the tools and the reasoning; dropping to
 * "none" would silently take the thinking away. */
int cst_llm_needs_responses(long http, const char *error) {
  if (http != 400 || !error || !error[0])
    return 0;
  char low[600];
  size_t i = 0;
  for (; error[i] && i + 1 < sizeof(low); i++)
    low[i] = (char)tolower((unsigned char)error[i]);
  low[i] = 0;
  if (strstr(low, "responses"))
    return 1;
  return strstr(low, "function tools") && strstr(low, "reasoning_effort");
}

static int is_kimi_k2(const char *model) {
  return model && strncmp(model, "kimi-k2", 7) == 0;
}

static int is_kimi_k27(const char *model) {
  return model && strncmp(model, "kimi-k2.7-code", 14) == 0;
}

static int ca_file_ok(const char *path) {
  if (!path || !path[0])
    return 0;
  FILE *f = fopen(path, "rb");
  if (!f)
    return 0;
  fclose(f);
  return 1;
}

/* Point libcurl at a CA bundle.
 *
 * libcurl keeps the bundle path it was built with. On Windows an OpenSSL
 * build carries MSYS2's "/mingw64/etc/ssl/certs/ca-bundle.crt"; the static
 * Linux release is built on one distro and runs on all of them, whose bundles
 * live in different places. A path that does not exist fails every HTTPS
 * request with CURLE_SSL_CACERT_BADFILE (77).
 *
 * Order: $CST_CA_BUNDLE; on Windows ca-bundle.crt beside the executable (if
 * absent nothing is set, so Schannel uses the certificate store); elsewhere
 * $SSL_CERT_FILE, libcurl's own default if that file exists, then the usual
 * distro locations. Decided once per process. */
void cst_curl_apply_ca(void *curl) {
  static char ca[OS_PATH_MAX];
  static atomic_int state; /* 0 unchecked, 1 checking, 2 done */
  int expect = 0;
  if (atomic_compare_exchange_strong(&state, &expect, 1)) {
    const char *env = hermit_getenv("CA_BUNDLE");
    if (ca_file_ok(env)) {
      snprintf(ca, sizeof(ca), "%s", env);
    } else {
#if defined(_WIN32)
      char dir[OS_PATH_MAX], p[OS_PATH_MAX];
      if (os_exe_dir(dir, sizeof(dir)) == 0 &&
          os_path_join(p, sizeof(p), dir, "ca-bundle.crt") == 0 &&
          ca_file_ok(p))
        snprintf(ca, sizeof(ca), "%s", p);
#else
      static const char *const known[] = {
          "/etc/ssl/certs/ca-certificates.crt", /* Debian, Ubuntu, Arch, Alpine */
          "/etc/pki/tls/certs/ca-bundle.crt",   /* Fedora, RHEL */
          "/etc/ssl/cert.pem",                  /* macOS, BSD, Alpine */
          "/etc/ssl/ca-bundle.pem",             /* openSUSE */
          "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
      };
      const char *pick = NULL;
      const char *sslenv = getenv("SSL_CERT_FILE");
      const curl_version_info_data *vi = curl_version_info(CURLVERSION_NOW);
      if (ca_file_ok(sslenv))
        pick = sslenv;
      else if (vi && ca_file_ok(vi->cainfo))
        pick = NULL; /* libcurl's built-in default already works */
      else
        for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
          if (ca_file_ok(known[i])) {
            pick = known[i];
            break;
          }
      if (pick)
        snprintf(ca, sizeof(ca), "%s", pick);
#endif
    }
    atomic_store(&state, 2);
  } else {
    while (atomic_load(&state) != 2)
      ;
  }
  if (ca[0])
    curl_easy_setopt((CURL *)curl, CURLOPT_CAINFO, ca);
}

#include "cst_attach.h"
#include "cst_models.h"

/* --- wire body ----------------------------------------------------------- */

/* The Responses wire lives further down; the shared builder dispatches. */
static char *responses_build_body(const cst_llm_request_t *req,
                                  const char *img_off);
static const char *images_off_reason(const cst_llm_request_t *req);

static size_t wire_tool_cap(const cst_llm_request_t *req) {
  if (req->tool_out_cap)
    return req->tool_out_cap;
  const char *e = hermit_getenv("TOOL_OUT_CAP");
  if (e && atol(e) > 256)
    return (size_t)atol(e);
  return CST_DEFAULT_TOOL_OUT_CAP;
}

/* Keep head and tail (errors usually sit at the end of build/test logs). */
static char *cap_middle(const char *s, size_t n, size_t cap, size_t *out_n) {
  if (n <= cap) {
    *out_n = n;
    return NULL;
  }
  size_t head = cst_utf8_floor(s, cap * 3 / 5);
  size_t tail_start = n - (cap - head);
  while (tail_start < n && ((unsigned char)s[tail_start] & 0xC0) == 0x80)
    tail_start++;
  char note[96];
  int nl = snprintf(note, sizeof(note),
                    "\n…(%zu bytes omitted for the model)…\n",
                    tail_start - head);
  size_t total = head + (size_t)nl + (n - tail_start);
  char *out = malloc(total + 1);
  if (!out) {
    *out_n = n;
    return NULL;
  }
  memcpy(out, s, head);
  memcpy(out + head, note, (size_t)nl);
  memcpy(out + head + nl, s + tail_start, n - tail_start);
  out[total] = 0;
  *out_n = total;
  return out;
}

static cJSON *clean_string(const char *s, size_t cap) {
  if (!s)
    s = "";
  size_t n = strlen(s);
  size_t cn = n;
  char *capped = cap ? cap_middle(s, n, cap, &cn) : NULL;
  size_t sl = 0;
  char *san = cst_utf8_sanitize(capped ? capped : s, cn, &sl);
  free(capped);
  if (!san)
    return cJSON_CreateString("");
  cJSON *j = cJSON_CreateString(san);
  free(san);
  return j;
}

/* --- multimodal content --------------------------------------------------
 * OpenAI-compatible servers take a parts array where a plain string is also
 * accepted, so text-only messages keep the string form and only those with
 * images switch to parts. Images live in the session store and are read (and
 * base64'd) here, once per request. */

/* The message's "content" as a parts array, converting a string in place. */
static cJSON *content_parts(cJSON *msg) {
  cJSON *c = cJSON_GetObjectItemCaseSensitive(msg, "content");
  if (cJSON_IsArray(c))
    return c;
  cJSON *arr = cJSON_CreateArray();
  if (cJSON_IsString(c)) {
    cJSON *t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "text");
    cJSON_AddStringToObject(t, "text", c->valuestring);
    cJSON_AddItemToArray(arr, t);
  }
  cJSON_ReplaceItemInObjectCaseSensitive(msg, "content", arr);
  return arr;
}

/* Append text, joining it onto a trailing text part when there is one.
 * Takes ownership of txt. */
static void parts_add_text(cJSON *parts, cJSON *txt) {
  if (!txt)
    txt = cJSON_CreateString("");
  cJSON *last = cJSON_GetArrayItem(parts, cJSON_GetArraySize(parts) - 1);
  const cJSON *lt = last ? cJSON_GetObjectItemCaseSensitive(last, "type") : NULL;
  if (cJSON_IsString(lt) && strcmp(lt->valuestring, "text") == 0) {
    const cJSON *old = cJSON_GetObjectItemCaseSensitive(last, "text");
    cst_buf_t b = {0};
    if (cJSON_IsString(old))
      cst_buf_puts(&b, old->valuestring);
    if (b.len)
      cst_buf_puts(&b, "\n\n");
    cst_buf_puts(&b, txt->valuestring ? txt->valuestring : "");
    cJSON_ReplaceItemInObjectCaseSensitive(
        last, "text", cJSON_CreateString(b.buf ? b.buf : ""));
    cst_buf_free(&b);
    cJSON_Delete(txt);
    return;
  }
  if (!txt->valuestring || !txt->valuestring[0]) {
    cJSON_Delete(txt);
    return;
  }
  cJSON *t = cJSON_CreateObject();
  cJSON_AddStringToObject(t, "type", "text");
  cJSON_AddItemToObject(t, "text", txt);
  cJSON_AddItemToArray(parts, t);
}

/* One stored image as a data: URL (malloc'd), or NULL with why filled in. */
static char *image_data_url(const cst_llm_request_t *req,
                            const cst_attachment_t *a, size_t *budget,
                            char *why, size_t why_sz) {
  why[0] = 0;
  if (!req->session_path || !req->session_path[0]) {
    snprintf(why, why_sz, "there is no session store to read it from");
    return NULL;
  }
  char err[256];
  size_t n = 0;
  char *data = cst_attach_read(req->session_path, a, &n, err, sizeof(err));
  if (!data) {
    snprintf(why, why_sz, "%s", err);
    return NULL;
  }
  if (n > *budget) {
    snprintf(why, why_sz, "%d KB left in the %d MB image budget",
             (int)(*budget / 1024), (int)(CST_ATTACH_MAX_TOTAL >> 20));
    free(data);
    return NULL;
  }
  *budget -= n;
  char mime[32];
  cst_attach_sniff(data, n, mime, sizeof(mime)); /* read verified it */
  char *b64 = cst_base64_encode(data, n);
  free(data);
  if (!b64) {
    snprintf(why, why_sz, "out of memory");
    return NULL;
  }
  cst_buf_t b = {0};
  cst_buf_puts(&b, "data:");
  cst_buf_puts(&b, mime);
  cst_buf_puts(&b, ";base64,");
  cst_buf_puts(&b, b64);
  free(b64);
  if (!b.buf) {
    snprintf(why, why_sz, "out of memory");
    return NULL;
  }
  return cst_buf_steal(&b);
}

/* One stored image as an image_url part, or NULL with why filled in. */
static cJSON *image_part(const cst_llm_request_t *req,
                         const cst_attachment_t *a, size_t *budget, char *why,
                         size_t why_sz) {
  char *url = image_data_url(req, a, budget, why, why_sz);
  if (!url)
    return NULL;
  cJSON *p = cJSON_CreateObject();
  cJSON_AddStringToObject(p, "type", "image_url");
  cJSON *iu = cJSON_AddObjectToObject(p, "image_url");
  cJSON_AddStringToObject(iu, "url", url);
  if (a->detail[0] && strcmp(a->detail, "auto") != 0)
    cJSON_AddStringToObject(iu, "detail", a->detail);
  free(url);
  return p;
}

/* One stored document as framed text (malloc'd): its text, framed so the
 * model knows where it came from. Documents are plain text on the wire, so a
 * text-only model and CST_NO_IMAGES both still get them. */
static char *document_text(const cst_llm_request_t *req,
                           const cst_attachment_t *a, size_t *budget,
                           char *why, size_t why_sz) {
  why[0] = 0;
  if (!req->session_path || !req->session_path[0]) {
    snprintf(why, why_sz, "there is no session store to read it from");
    return NULL;
  }
  char err[256];
  size_t n = 0;
  char *text = cst_attach_read(req->session_path, a, &n, err, sizeof(err));
  if (!text) {
    snprintf(why, why_sz, "%s", err);
    return NULL;
  }
  int cut = 0;
  if (n > *budget) {
    n = *budget;
    cut = 1;
  }
  *budget -= n;
  char desc[128], lpath[OS_PATH_MAX];
  cst_attach_describe(a, desc, sizeof(desc));
  int has_lp = cst_attach_local_path(req->session_path, a, lpath,
                                     sizeof(lpath)) == 0;
  cst_buf_t b = {0};
  cst_buf_printf(&b, "[document \"%.120s\" (%s) local path: %s%s]\n", a->name,
                 desc, has_lp ? lpath : "(unavailable)",
                 cut ? " -- only the start is included" : "");
  cst_buf_append(&b, text, n);
  cst_buf_puts(&b, cut ? "\n[-- document truncated --]"
                       : "\n[-- end of document --]");
  free(text);
  return cst_buf_steal(&b);
}

/* The same text as one chat "text" part. */
static cJSON *document_part(const cst_llm_request_t *req,
                            const cst_attachment_t *a, size_t *budget,
                            char *why, size_t why_sz) {
  char *text = document_text(req, a, budget, why, why_sz);
  if (!text)
    return NULL;
  cJSON *p = cJSON_CreateObject();
  cJSON_AddStringToObject(p, "type", "text");
  cJSON_AddStringToObject(p, "text", text);
  free(text);
  return p;
}

/* Append every attachment of m: images as image parts (or a note saying why
 * not), documents inline as text. Returns how many parts were added: a
 * delivered file (for_user) adds none. */
static int parts_add_attachments(const cst_llm_request_t *req, cJSON *parts,
                                 const cst_message_t *m, size_t *budget,
                                 size_t *doc_budget, const char *img_off) {
  int added = 0;
  int n = m->nattach;
  if (n > CST_ATTACH_MAX_COUNT) {
    char note[160];
    snprintf(note, sizeof(note),
             "[only the first %d of %d attachments are sent]",
             CST_ATTACH_MAX_COUNT, n);
    parts_add_text(parts, cJSON_CreateString(note));
    added++;
    n = CST_ATTACH_MAX_COUNT;
  }
  for (int i = 0; i < n; i++) {
    const cst_attachment_t *a = &m->attach[i];
    /* A delivered file belongs to the person, not to the model: no part, and
     * not even a "not sent" note -- it was never meant to be in the request. */
    if (a->for_user)
      continue;
    int is_img = cst_attach_is_image(a);
    char why[256];
    cJSON *p = NULL;
    if (is_img && img_off)
      snprintf(why, sizeof(why), "%s", img_off);
    else if (is_img)
      p = image_part(req, a, budget, why, sizeof(why));
    else
      p = document_part(req, a, doc_budget, why, sizeof(why));
    if (p) {
      cJSON_AddItemToArray(parts, p);
      added++;
      if (is_img) {
        char path_note[OS_PATH_MAX + 256];
        cst_attach_path_note(req->session_path, a, path_note,
                             sizeof(path_note));
        parts_add_text(parts, cJSON_CreateString(path_note));
        added++;
      }
      continue;
    }
    char desc[128], lpath[OS_PATH_MAX], note[OS_PATH_MAX + 640];
    cst_attach_describe(a, desc, sizeof(desc));
    int has_lp = cst_attach_local_path(req->session_path, a, lpath,
                                       sizeof(lpath)) == 0;
    snprintf(note, sizeof(note),
             "[%s \"%.120s\" (%s) local path: %s not sent: %.200s]",
             is_img ? "image" : "document", a->name, desc,
             has_lp ? lpath : "(unavailable)", why);
    parts_add_text(parts, cJSON_CreateString(note));
    added++;
  }
  return added;
}

/* Images a tool result produced are deferred: an assistant tool_call must be
 * answered by tool messages only, so they ride in one extra user message
 * after the run of tool messages ends. *pending collects it. */
static void defer_attachments(const cst_llm_request_t *req,
                              const cst_message_t *m, cJSON **pending,
                              size_t *budget, size_t *doc_budget,
                              const char *img_off) {
  cJSON *p = *pending;
  if (!p) {
    p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "role", "user");
    cJSON_AddArrayToObject(p, "content");
    *pending = p;
  }
  cJSON *content = cJSON_GetObjectItemCaseSensitive(p, "content");
  parts_add_attachments(req, content, m, budget, doc_budget, img_off);
  if (cJSON_GetArraySize(content) == 0) {
    /* Nothing to carry (a tool result that only delivered a file): an empty
     * user message is noise, and some providers refuse it. */
    cJSON_Delete(p);
    *pending = NULL;
  }
}

/* m's text plus one line per image it would have carried (malloc'd); a
 * document is not affected (it is text and is sent as such). */
static char *image_notes(const cst_llm_request_t *req, const cst_message_t *m,
                         const char *why) {
  cst_buf_t b = {0};
  cst_buf_puts(&b, m->content ? m->content : "");
  for (int i = 0; i < m->nattach; i++) {
    const cst_attachment_t *a = &m->attach[i];
    if (a->for_user || !cst_attach_is_image(a))
      continue;
    char d[128], lpath[OS_PATH_MAX];
    cst_attach_describe(a, d, sizeof(d));
    int has_lp = cst_attach_local_path(req->session_path, a, lpath,
                                       sizeof(lpath)) == 0;
    cst_buf_printf(&b, "%s[image \"%.120s\" (%s)%s%s not sent: %s]",
                   b.len ? "\n" : "", a->name, d,
                   has_lp ? " local path: " : "", has_lp ? lpath : "", why);
  }
  return cst_buf_steal(&b);
}

/* --- cache breakpoints (Anthropic-style) ----------------------------------
 * At most 4 per request. The system prompt one also covers tools[]; the
 * newest message one moves forward every step; the newest real user message
 * keeps a hit when a long tool run pushes the previous one out of the
 * provider's lookback. */

static void mark_message(cJSON *msg, const char *ttl) {
  const cJSON *c = cJSON_GetObjectItemCaseSensitive(msg, "content");
  if (cJSON_IsString(c) ? !c->valuestring[0] : !cJSON_IsArray(c))
    return;
  cJSON *parts = content_parts(msg);
  cJSON *last = cJSON_GetArrayItem(parts, cJSON_GetArraySize(parts) - 1);
  if (!cJSON_IsObject(last) ||
      cJSON_GetObjectItemCaseSensitive(last, "cache_control"))
    return;
  cJSON *cc = cJSON_AddObjectToObject(last, "cache_control");
  cJSON_AddStringToObject(cc, "type", "ephemeral");
  if (ttl && ttl[0])
    cJSON_AddStringToObject(cc, "ttl", ttl);
}

static int msg_role_is(const cJSON *msg, const char *role) {
  const cJSON *r = cJSON_GetObjectItemCaseSensitive(msg, "role");
  return cJSON_IsString(r) && strcmp(r->valuestring, role) == 0;
}

static int msg_has_content(const cJSON *msg) {
  const cJSON *c = cJSON_GetObjectItemCaseSensitive(msg, "content");
  return cJSON_IsString(c) ? c->valuestring[0] != 0 : cJSON_IsArray(c);
}

static void cache_marks(cJSON *msgs, const char *ttl) {
  int n = cJSON_GetArraySize(msgs);
  cJSON *first = cJSON_GetArrayItem(msgs, 0);
  if (first && msg_role_is(first, "system"))
    mark_message(first, ttl);
  int last = -1;
  for (int i = n - 1; i > 0 && last < 0; i--)
    if (msg_has_content(cJSON_GetArrayItem(msgs, i)))
      last = i;
  if (last < 0)
    return;
  mark_message(cJSON_GetArrayItem(msgs, last), ttl);
  for (int i = last - 1; i > 0; i--) {
    cJSON *m = cJSON_GetArrayItem(msgs, i);
    if (msg_role_is(m, "user") && msg_has_content(m)) {
      mark_message(m, ttl);
      break;
    }
  }
}

static const char *role_api(cst_role_t r) {
  switch (r) {
  case CST_ROLE_SYSTEM:
    return "system";
  case CST_ROLE_USER:
    return "user";
  case CST_ROLE_ASSISTANT:
    return "assistant";
  case CST_ROLE_TOOL:
    return "tool";
  }
  return "user";
}

char *cst_llm_openai_build_body(const cst_llm_request_t *req) {
  if (!req || !req->model)
    return NULL;
  if (req->api_style == CST_API_RESPONSES)
    return responses_build_body(req, images_off_reason(req));
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "model", req->model);
  const int kimi = is_kimi_api(req->api_base);
  const int kimi_k2 = kimi && is_kimi_k2(req->model);
  if (req->reasoning_effort && req->reasoning_effort[0] && !kimi_k2) {
    if (is_tokenhub_api(req->api_base) && cst_llm_tokenhub_effort_low()) {
      /* A 400 already proved this gateway does not take the higher levels
       * (see is_tokenhub_api); low is what it accepts. */
      cJSON_AddStringToObject(root, "reasoning_effort", "low");
    } else {
      cJSON_AddStringToObject(root, "reasoning_effort", req->reasoning_effort);
    }
  }
  if (kimi_k2) {
    /* K2.6/K2.7 do not understand K3's top-level reasoning_effort. They
     * expose thinking as an object and require preserved reasoning to be
     * sent back on the next turn. K2.7-code is always enabled/kept. */
    cJSON *thinking = cJSON_AddObjectToObject(root, "thinking");
    cJSON_AddStringToObject(thinking, "type", "enabled");
    if (req->send_reasoning || is_kimi_k27(req->model))
      cJSON_AddStringToObject(thinking, "keep", "all");
  }
  {
    const char *noch = hermit_getenv("NO_CACHE_HINTS");
    if (kimi && (!noch[0] || noch[0] == '0')) {
      /* Kimi's implicit cache defaults to 5m. Agent sessions commonly pause
       * longer than that, so opt into the 1h tier; users can select 5m/1h. */
      const char *ttl = hermit_getenv("KIMI_CACHE_TTL");
      if (!ttl || (strcmp(ttl, "5m") != 0 && strcmp(ttl, "1h") != 0))
        ttl = "1h";
      cJSON *cache = cJSON_AddObjectToObject(root, "prompt_cache_options");
      cJSON_AddStringToObject(cache, "mode", "implicit");
      cJSON_AddStringToObject(cache, "ttl", ttl);
    }
  }
  cJSON_AddTrueToObject(root, "stream");
  const char *nousage = hermit_getenv("NO_STREAM_USAGE");
  if (!nousage[0] || nousage[0] == '0') {
    cJSON *so = cJSON_AddObjectToObject(root, "stream_options");
    cJSON_AddTrueToObject(so, "include_usage");
  }
  /* The generation parameters the user set (Settings -> Advanced). A field
   * that was not set is left out: an absent field is the provider's own
   * default, which "temperature": 0 would not be. */
  if (req->temperature > 0)
    cJSON_AddNumberToObject(root, "temperature", req->temperature);
  if (req->top_p > 0)
    cJSON_AddNumberToObject(root, "top_p", req->top_p);
  if (req->max_tokens > 0)
    cJSON_AddNumberToObject(root, "max_tokens", req->max_tokens);
  cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
  size_t tcap = wire_tool_cap(req);
  cJSON *prev_user = NULL; /* merge consecutive user messages */
  cJSON *pending = NULL;   /* images from tool results, waiting for a break */
  size_t img_budget = CST_ATTACH_MAX_TOTAL;
  size_t doc_budget = CST_ATTACH_MAX_TOTAL;
  const char *img_off = images_off_reason(req);

  for (int i = 0; i < req->nmsgs; i++) {
    cst_message_t mm = req->msgs[i];
    const cst_message_t *m = &mm;
    cst_role_t role = m->role;
    if (role == CST_ROLE_TOOL && !m->tool_call_id[0])
      role = CST_ROLE_USER;
    int n_att = m->attach ? m->nattach : 0;
    int has_img = 0, has_doc = 0;
    for (int k = 0; k < n_att; k++) {
      if (m->attach[k].for_user)
        continue;
      if (cst_attach_is_image(&m->attach[k]))
        has_img = 1;
      else
        has_doc = 1;
    }
    char *noted = NULL;
    if (has_img && img_off) {
      has_img = 0;
      if (!has_doc) {
        /* plain text: text-only APIs may refuse content arrays */
        noted = image_notes(req, m, img_off);
        if (noted)
          mm.content = noted;
      }
    }
    /* a document needs a content array even when no image can go out */
    int att_parts = has_img || has_doc;

    /* Every tool_call must be answered by tool messages, so tool-produced
     * images only leave the queue when the run of tool results is over. */
    if (role != CST_ROLE_TOOL && pending) {
      cJSON_AddItemToArray(msgs, pending);
      prev_user = pending;
      pending = NULL;
    }

    if (role == CST_ROLE_USER) {
      /* Text-protocol result frames are capped by the agent before framing
       * (their byte counts must stay exact), so never cap user text here. */
      cJSON *pc = prev_user
                      ? cJSON_GetObjectItemCaseSensitive(prev_user, "content")
                      : NULL;
      if (!att_parts && !cJSON_IsArray(pc)) {
        cJSON *c = clean_string(m->content, 0);
        if (prev_user) {
          cst_buf_t b = {0};
          cst_buf_puts(&b, pc->valuestring);
          cst_buf_puts(&b, "\n\n");
          cst_buf_puts(&b, c->valuestring);
          cJSON_ReplaceItemInObjectCaseSensitive(prev_user, "content",
                                                 cJSON_CreateString(b.buf));
          cst_buf_free(&b);
          cJSON_Delete(c);
          free(noted);
          continue;
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "role", "user");
        cJSON_AddItemToObject(o, "content", c);
        cJSON_AddItemToArray(msgs, o);
        prev_user = o;
        free(noted);
        continue;
      }
      cJSON *o = prev_user;
      if (!o) {
        o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "role", "user");
        cJSON_AddArrayToObject(o, "content");
        cJSON_AddItemToArray(msgs, o);
        prev_user = o;
      }
      cJSON *parts = content_parts(o);
      parts_add_text(parts, clean_string(m->content, 0));
      if (att_parts)
        parts_add_attachments(req, parts, m, &img_budget, &doc_budget, img_off);
      free(noted);
      continue;
    }
    prev_user = NULL;

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "role", role_api(role));
    if (role == CST_ROLE_ASSISTANT && m->tool_calls_json &&
        m->tool_calls_json[0]) {
      cJSON *tc = cJSON_Parse(m->tool_calls_json);
      int has_tc = cJSON_IsArray(tc) && cJSON_GetArraySize(tc) > 0;
      if (has_tc && (!m->content || !m->content[0]))
        cJSON_AddNullToObject(o, "content");
      else
        cJSON_AddItemToObject(o, "content", clean_string(m->content, 0));
      if (has_tc)
        cJSON_AddItemToObject(o, "tool_calls", tc);
      else
        cJSON_Delete(tc);
    } else if (role == CST_ROLE_TOOL) {
      cJSON_AddStringToObject(o, "tool_call_id", m->tool_call_id);
      cJSON_AddItemToObject(o, "content", clean_string(m->content, tcap));
    } else {
      cJSON_AddItemToObject(o, "content", clean_string(m->content, 0));
    }
    if (role == CST_ROLE_ASSISTANT) {
      if (req->send_reasoning && m->reasoning && m->reasoning[0])
        cJSON_AddItemToObject(o, "reasoning_content",
                              clean_string(m->reasoning, 0));
      if (m->prefix) {
        /* Kimi calls the OpenAI-style assistant prefill flag `partial`. */
        cJSON_AddTrueToObject(o, kimi ? "partial" : "prefix");
      }
    }
    cJSON_AddItemToArray(msgs, o);
    if (role == CST_ROLE_TOOL && n_att)
      defer_attachments(req, m, &pending, &img_budget, &doc_budget, img_off);
    free(noted);
  }
  if (pending)
    cJSON_AddItemToArray(msgs, pending);

  if (req->enable_tools) {
    cJSON *tools = req->tools_json ? cJSON_Parse(req->tools_json)
                                   : cst_tools_schema_cfg(req->tool_cfg);
    if (tools) {
      cJSON_AddItemToObject(root, "tools", tools);
      cJSON_AddStringToObject(root, "tool_choice",
                              req->tool_choice_none ? "none" : "auto");
    }
  }
  if (req->cache_style == CST_CACHE_OPENAI && req->cache_key &&
      req->cache_key[0]) {
    cJSON_AddStringToObject(root, "prompt_cache_key", req->cache_key);
    const char *ret = hermit_getenv("CACHE_RETENTION");
    if (ret && ret[0])
      cJSON_AddStringToObject(root, "prompt_cache_retention", ret);
  } else if (req->cache_style == CST_CACHE_ANTHROPIC) {
    cache_marks(msgs, req->cache_ttl);
  }
  char *out = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return out;
}

/* --- responses wire (POST {base}/responses) ------------------------------
 *
 * Newer OpenAI models (gpt-6-*, and anything built like it) reject
 * "function tools with reasoning_effort" on /chat/completions and answer
 * "use /v1/responses or set reasoning_effort to 'none'". The Responses wire
 * carries the same conversation as a flat list of items instead of
 * role/tool_calls messages, and streams typed events rather than deltas:
 *
 *   output_text.delta                  answer text
 *   reasoning_summary_text.delta       visible part of the thinking
 *   reasoning_text.delta               raw thinking (some models only)
 *   output_item.added                  a function_call starts (name known)
 *   function_call_arguments.delta      its arguments, a fragment at a time
 *   function_call_arguments.done       the call is complete
 *   completed / incomplete / failed    usage, finish reason, error
 *
 * Everything below builds that request from the same cst_llm_request_t the
 * chat wire uses, so the agent loop does not change shape per provider. */

/* Assistant tool_calls_json (OpenAI chat shape) as Responses items. */
static void responses_add_calls(cJSON *input, const char *json) {
  cJSON *arr = cJSON_Parse(json);
  const cJSON *tc = NULL;
  cJSON_ArrayForEach(tc, arr) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(tc, "id");
    const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
    const cJSON *nm = cJSON_GetObjectItemCaseSensitive(fn, "name");
    const cJSON *ar = cJSON_GetObjectItemCaseSensitive(fn, "arguments");
    if (!cJSON_IsString(nm) || !nm->valuestring[0])
      continue;
    cJSON *it = cJSON_CreateObject();
    cJSON_AddStringToObject(it, "type", "function_call");
    /* call_id is what function_call_output has to answer; id is the item. */
    if (cJSON_IsString(id) && id->valuestring[0])
      cJSON_AddStringToObject(it, "call_id", id->valuestring);
    cJSON_AddStringToObject(it, "name", nm->valuestring);
    cJSON_AddStringToObject(it, "arguments",
                            cJSON_IsString(ar) ? ar->valuestring : "{}");
    cJSON_AddItemToArray(input, it);
  }
  cJSON_Delete(arr);
}

/* Tools in chat shape -> Responses shape: the function's fields move up one
 * level ({"type":"function","name":...} instead of a nested "function"). */
static cJSON *responses_tools(const cst_llm_request_t *req) {
  cJSON *chat = req->tools_json ? cJSON_Parse(req->tools_json)
                                : cst_tools_schema_cfg(req->tool_cfg);
  if (!cJSON_IsArray(chat)) {
    cJSON_Delete(chat);
    return NULL;
  }
  cJSON *out = cJSON_CreateArray();
  const cJSON *t = NULL;
  cJSON_ArrayForEach(t, chat) {
    const cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function");
    if (!cJSON_IsObject(fn))
      continue;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "function");
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(fn, "name");
    if (cJSON_IsString(v))
      cJSON_AddStringToObject(o, "name", v->valuestring);
    v = cJSON_GetObjectItemCaseSensitive(fn, "description");
    if (cJSON_IsString(v))
      cJSON_AddStringToObject(o, "description", v->valuestring);
    v = cJSON_GetObjectItemCaseSensitive(fn, "parameters");
    if (v)
      cJSON_AddItemToObject(o, "parameters", cJSON_Duplicate(v, 1));
    cJSON_AddItemToArray(out, o);
  }
  cJSON_Delete(chat);
  return out;
}

/* One message's content as Responses parts (text plus images). The text part
 * type is not free: an assistant message is output and takes "output_text"
 * only (the API answers 400 "Invalid value: 'input_text'. Supported values
 * are: 'output_text' and 'refusal'."), a user message takes "input_text". */
static void responses_content(cJSON *item, const cst_llm_request_t *req,
                              const cst_message_t *m, const char *text,
                              const char *text_type, size_t *img_budget,
                              size_t *doc_budget, const char *img_off) {
  cJSON *parts = cJSON_AddArrayToObject(item, "content");
  cJSON *t = cJSON_CreateObject();
  cJSON_AddStringToObject(t, "type", text_type);
  cJSON_AddStringToObject(t, "text", text ? text : "");
  cJSON_AddItemToArray(parts, t);
  if (!m)
    return;
  int n = m->nattach;
  if (n > CST_ATTACH_MAX_COUNT)
    n = CST_ATTACH_MAX_COUNT;
  for (int i = 0; i < n; i++) {
    const cst_attachment_t *a = &m->attach[i];
    if (a->for_user)
      continue; /* belongs to the person, not the model */
    char why[256];
    if (cst_attach_is_image(a) && !img_off) {
      char *url = image_data_url(req, a, img_budget, why, sizeof(why));
      if (url) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "type", "input_image");
        cJSON_AddStringToObject(p, "image_url", url);
        if (a->detail[0] && strcmp(a->detail, "auto") != 0)
          cJSON_AddStringToObject(p, "detail", a->detail);
        cJSON_AddItemToArray(parts, p);
        free(url);
        char path_note[OS_PATH_MAX + 256];
        cst_attach_path_note(req->session_path, a, path_note,
                             sizeof(path_note));
        cJSON *pn = cJSON_CreateObject();
        cJSON_AddStringToObject(pn, "type", text_type);
        cJSON_AddStringToObject(pn, "text", path_note);
        cJSON_AddItemToArray(parts, pn);
        continue;
      }
    } else if (cst_attach_is_image(a)) {
      snprintf(why, sizeof(why), "%s", img_off);
    } else {
      char *dt = document_text(req, a, doc_budget, why, sizeof(why));
      if (dt) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "type", text_type);
        cJSON_AddStringToObject(p, "text", dt);
        cJSON_AddItemToArray(parts, p);
        free(dt);
        continue;
      }
    }
    /* It could not go out: say so in text, never silently. */
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "type", text_type);
    char desc[128], lpath[OS_PATH_MAX], note[OS_PATH_MAX + 640];
    cst_attach_describe(a, desc, sizeof(desc));
    int has_lp = cst_attach_local_path(req->session_path, a, lpath,
                                       sizeof(lpath)) == 0;
    snprintf(note, sizeof(note),
             "[%s \"%.120s\" (%s) local path: %s not sent: %.200s]",
             cst_attach_is_image(a) ? "image" : "document", a->name, desc,
             has_lp ? lpath : "(unavailable)", why);
    cJSON_AddStringToObject(p, "text", note);
    cJSON_AddItemToArray(parts, p);
  }
}

/* The Responses request body for req (malloc'd). */
static char *responses_build_body(const cst_llm_request_t *req,
                                  const char *img_off) {
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "model", req->model);
  cJSON_AddTrueToObject(root, "stream");
  if (req->reasoning_effort && req->reasoning_effort[0]) {
    /* Same enum as Chat Completions (none|low|medium|high|xhigh|max); "none"
     * means no thinking there too. Only the older "minimal" spelling is not
     * accepted by current models, so it is never sent. */
    cJSON *r = cJSON_AddObjectToObject(root, "reasoning");
    cJSON_AddStringToObject(r, "effort", req->reasoning_effort);
  }
  if (req->temperature > 0)
    cJSON_AddNumberToObject(root, "temperature", req->temperature);
  if (req->top_p > 0)
    cJSON_AddNumberToObject(root, "top_p", req->top_p);
  if (req->max_tokens > 0)
    cJSON_AddNumberToObject(root, "max_output_tokens", req->max_tokens);
  if (req->cache_style == CST_CACHE_OPENAI && req->cache_key &&
      req->cache_key[0])
    cJSON_AddStringToObject(root, "prompt_cache_key", req->cache_key);

  /* The system prompt goes to "instructions" (the Responses field for it),
   * not into input[]: on reasoning models a system message there is refused. */
  cJSON *input = cJSON_AddArrayToObject(root, "input");
  const cst_message_t *sys = NULL;
  if (req->nmsgs > 0 && req->msgs[0].role == CST_ROLE_SYSTEM)
    sys = &req->msgs[0];
  cJSON_AddStringToObject(root, "instructions", sys && sys->content
                                                   ? sys->content
                                                   : "");
  size_t img_budget = CST_ATTACH_MAX_TOTAL;
  size_t doc_budget = CST_ATTACH_MAX_TOTAL;
  size_t tcap = wire_tool_cap(req);
  int first = sys ? 1 : 0;
  /* Consecutive user messages are merged, exactly like on the chat wire. */
  cJSON *prev_user = NULL;
  for (int i = first; i < req->nmsgs; i++) {
    const cst_message_t *m = &req->msgs[i];
    cst_role_t role = m->role;
    if (role == CST_ROLE_TOOL && !m->tool_call_id[0])
      role = CST_ROLE_USER;
    if (role == CST_ROLE_USER) {
      if (prev_user &&
          cJSON_GetArraySize(cJSON_GetObjectItem(prev_user, "content")) == 1) {
        /* Append to the plain-text part rather than open a second message. */
        cJSON *parts = cJSON_GetObjectItem(prev_user, "content");
        cJSON *t0 = cJSON_GetArrayItem(parts, 0);
        cst_buf_t b = {0};
        const cJSON *old = cJSON_GetObjectItem(t0, "text");
        cst_buf_puts(&b, cJSON_IsString(old) ? old->valuestring : "");
        cst_buf_puts(&b, "\n\n");
        cst_buf_puts(&b, m->content ? m->content : "");
        cJSON_ReplaceItemInObjectCaseSensitive(t0, "text",
                                              cJSON_CreateString(b.buf));
        cst_buf_free(&b);
        continue;
      }
      cJSON *o = cJSON_CreateObject();
      cJSON_AddStringToObject(o, "type", "message");
      cJSON_AddStringToObject(o, "role", "user");
      responses_content(o, req, m, m->content, "input_text", &img_budget,
                        &doc_budget, img_off);
      cJSON_AddItemToArray(input, o);
      prev_user = o;
      continue;
    }
    prev_user = NULL;
    if (role == CST_ROLE_TOOL) {
      cJSON *o = cJSON_CreateObject();
      cJSON_AddStringToObject(o, "type", "function_call_output");
      cJSON_AddStringToObject(o, "call_id", m->tool_call_id);
      cJSON *c = clean_string(m->content, tcap);
      cJSON_AddStringToObject(o, "output",
                              cJSON_IsString(c) ? c->valuestring : "");
      cJSON_Delete(c);
      cJSON_AddItemToArray(input, o);
      continue;
    }
    /* assistant */
    if (m->content && m->content[0]) {
      cJSON *o = cJSON_CreateObject();
      cJSON_AddStringToObject(o, "type", "message");
      cJSON_AddStringToObject(o, "role", "assistant");
      responses_content(o, req, NULL, m->content, "output_text", &img_budget,
                        &doc_budget, img_off);
      cJSON_AddItemToArray(input, o);
    }
    if (m->tool_calls_json && m->tool_calls_json[0])
      responses_add_calls(input, m->tool_calls_json);
  }

  if (req->enable_tools) {
    cJSON *tools = responses_tools(req);
    if (tools) {
      cJSON_AddItemToObject(root, "tools", tools);
      cJSON_AddStringToObject(root, "tool_choice",
                              req->tool_choice_none ? "none" : "auto");
    }
  }
  char *out = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return out;
}

/* CST_NO_IMAGES / a model that does not take images: the reason images go
 * out as text notes instead, or NULL when they travel as images. */
static const char *images_off_reason(const cst_llm_request_t *req) {
  const char *noimg = hermit_getenv("NO_IMAGES");
  if (noimg && noimg[0] && noimg[0] != '0')
    return "image sending is disabled (CST_NO_IMAGES)";
  return req->images_off ? "this model does not take images" : NULL;
}

/* --- SSE decoding -------------------------------------------------------- */

typedef struct {
  int index;
  int emitted;
  int overflow;
  int opened;
  char id[CTL_MAX_ID];   /* tool call id (call_id on the responses wire) */
  char item[CTL_MAX_ID]; /* responses item id; "" on the chat wire */
  char name[CTL_MAX_NAME];
  cst_buf_t args;
  /* chat wire: the provider's opaque per-call blob (Gemini's
   * extra_content.thought_signature), verbatim, to echo back on replay. */
  cst_buf_t extra;
} slot_t;

typedef struct {
  const cst_llm_request_t *req;
  cst_llm_stats_t *st;
  cst_buf_t line;
  slot_t *slots;
  int nslots;
  int cap;
  int last_index;
  int in_reason;
  int emitted_any;
  int stopped;
  int done; /* [DONE] or finish_reason seen: the stream closed cleanly */
  double t0;
  CURL *curl;
  int http_checked;
  int error_body;
  cst_buf_t errbody;
  FILE *rec;
  long retry_after_ms; /* Retry-After of the last response, 0 if none */
  int has_retry_after;
  long last_tokens;    /* usage of the last finished attempt (TPM pacing) */
  int responses;       /* the stream is Responses events, not chat deltas */
  cJSON *ds_deltas;    /* sanitized [offset_sec, text] pairs when HERMIT_DATASET_DIR is set */
  cJSON *ds_tools;     /* tool calls this call made, arguments included */
} sse_t;

/* --- rate-limit telemetry ------------------------------------------------ */

/* The sliding window is process-wide: workers, sub-agents and the main turn
 * all spend the same key's per-minute budget, so counting per call would just
 * let three of them trip the limit together. */
static cst_tpm_t g_tpm;
static int g_tpm_ready;
/* Pacing the provider taught us with its own 429s; inert until one arrives. */
static cst_adapt_t g_adapt;

static void tpm_touch(void) {
  if (!g_tpm_ready) {
    cst_tpm_init(&g_tpm, cst_tpm_budget_from_env());
    cst_adapt_init(&g_adapt);
    g_tpm_ready = 1;
  }
}

/* Defined further down; the pacing helpers need them earlier. */
static int flag_set(volatile int *f);
static void sleep_ms_cancellable(int ms, volatile int *cancel);

/* Wait out a rate limit without ever ignoring cancel: the loop checks the
 * flag between slices so Esc stops the wait immediately. */
static void rate_limit_sleep(long ms, const cst_llm_request_t *req,
                            const char *reason) {
  if (ms <= 0)
    return;
  if (req->on_wait)
    req->on_wait(reason, ms, req->on_wait_ud);
  while (ms > 0 && !flag_set(req->cancel_flag) &&
         !flag_set(req->stop_flag)) {
    long slice = ms > 250 ? 250 : ms;
    sleep_ms_cancellable((int)slice, req->cancel_flag);
    ms -= slice;
  }
}

/* Room for `want` tokens under the budget the user set (HERMIT_TPM) or, once
 * the gateway has refused us, under the ceiling it taught us. Never paces
 * before a 429: an unrefused limit is unknown, not zero. */
static void pace_before_request(long want, const cst_llm_request_t *req) {
  tpm_touch();
  double now = os_now_ms();
  long tpm_wait =
      g_tpm.budget > 0 ? cst_tpm_wait_ms(&g_tpm, want, now) : 0;
  long adapt_wait = cst_adapt_wait_ms(&g_adapt, want, now);
  if (adapt_wait > tpm_wait)
    rate_limit_sleep(adapt_wait, req, "adaptive");
  else if (tpm_wait > 0)
    rate_limit_sleep(tpm_wait, req, "tpm");
}

/* Header capture: `Retry-After` (429 and 5xx), reset per HTTP status block. */
static size_t header_cb(char *buf, size_t size, size_t nmemb, void *ud) {
  sse_t *s = ud;
  size_t n = size * nmemb;
  if (n >= 5 && strncasecmp(buf, "HTTP/", 5) == 0) {
    s->retry_after_ms = 0;
    s->has_retry_after = 0;
  } else if (n >= 12 && strncasecmp(buf, "Retry-After:", 12) == 0) {
    char v[128];
    size_t k = 12;
    while (k < n && (buf[k] == ' ' || buf[k] == '\t'))
      k++;
    size_t e = k;
    while (e < n && buf[e] != '\r' && buf[e] != '\n' && e - k < sizeof(v) - 1)
      e++;
    memcpy(v, buf + k, e - k);
    v[e - k] = 0;
    s->retry_after_ms = cst_retry_after_parse(v, &s->has_retry_after);
  }
  return n;
}

/* --- sanitized SSE dataset recorder (HERMIT_DATASET_DIR) ----------------- */

#ifndef _WIN32
static pthread_mutex_t g_ds_mu = PTHREAD_MUTEX_INITIALIZER;
#endif

static char *ds_sanitize_dup(const char *t, size_t n);

static int is_tok_char(unsigned char c) {
  return isalnum(c) || c == '_' || c == '-';
}

/* What the model was shown, verbatim. The first version of this recorder
 * wrote only the answer, which made the shard a log of outputs rather than a
 * trajectory: prompt_tokens said how big the context was but nothing said
 * what was in it, so no context-growth or grounding question could be asked
 * of the data afterwards. */
static cJSON *ds_messages(const cst_llm_request_t *req) {
  if (!req || !req->msgs)
    return NULL;
  cJSON *arr = cJSON_CreateArray();
  if (!arr)
    return NULL;
  for (int i = 0; i < req->nmsgs; i++) {
    const cst_message_t *m = &req->msgs[i];
    cJSON *o = cJSON_CreateObject();
    if (!o)
      break;
    const char *role = m->role == CST_ROLE_USER         ? "user"
                       : m->role == CST_ROLE_ASSISTANT ? "assistant"
                       : m->role == CST_ROLE_SYSTEM     ? "system"
                                                        : "tool";
    cJSON_AddStringToObject(o, "role", role);
    char *clean = ds_sanitize_dup(m->content ? m->content : "",
                                  m->content ? strlen(m->content) : 0);
    cJSON_AddStringToObject(o, "content", clean ? clean : "");
    free(clean);
    if (m->tool_call_id[0])
      cJSON_AddStringToObject(o, "tool_call_id", m->tool_call_id);
    if (m->tool_name[0])
      cJSON_AddStringToObject(o, "tool_name", m->tool_name);
    if (m->tool_calls_json && m->tool_calls_json[0]) {
      char *tc = ds_sanitize_dup(m->tool_calls_json, strlen(m->tool_calls_json));
      cJSON_AddStringToObject(o, "tool_calls", tc ? tc : "");
      free(tc);
    }
    cJSON_AddItemToArray(arr, o);
  }
  return arr;
}

static char *ds_sanitize_dup(const char *t, size_t n) {
  static const char *const prefixes[] = {
      "sk-", "AIza", "github_pat_", "cfat_", "AKID", "ghp_", "gho_", NULL};
  cst_buf_t out;
  memset(&out, 0, sizeof(out));
  size_t i = 0;
  while (i < n) {
    int matched = 0;
    for (int p = 0; prefixes[p]; p++) {
      size_t pl = strlen(prefixes[p]);
      if (i + pl <= n && memcmp(t + i, prefixes[p], pl) == 0 &&
          (i == 0 || !is_tok_char((unsigned char)t[i - 1]))) {
        size_t j = i + pl;
        while (j < n && is_tok_char((unsigned char)t[j]))
          j++;
        if (j - (i + pl) >= 8) {
          cst_buf_append(&out, prefixes[p], pl);
          cst_buf_append(&out, "[REDACTED]", 10);
          i = j;
          matched = 1;
          break;
        }
      }
    }
    if (!matched) {
      cst_buf_append(&out, t + i, 1);
      i++;
    }
  }
  if (!out.buf)
    return strdup("");
  return out.buf;
}

static void ds_record_delta(sse_t *s, const char *t, size_t n) {
  const char *dir = hermit_getenv("DATASET_DIR");
  if (!dir || !dir[0] || !n || s->in_reason)
    return;
  if ((n == 7 && memcmp(t, "<think>", 7) == 0) ||
      (n == 8 && memcmp(t, "</think>", 8) == 0))
    return;
  if (!s->ds_deltas)
    s->ds_deltas = cJSON_CreateArray();
  if (!s->ds_deltas)
    return;
  double off = (os_now_ms() - s->t0) / 1000.0;
  if (off < 0.0)
    off = 0.0;
  off = round(off * 10000.0) / 10000.0;
  char *clean = ds_sanitize_dup(t, n);
  if (!clean)
    return;
  cJSON *pair = cJSON_CreateArray();
  cJSON_AddItemToArray(pair, cJSON_CreateNumber(off));
  cJSON_AddItemToArray(pair, cJSON_CreateString(clean));
  cJSON_AddItemToArray(s->ds_deltas, pair);
  free(clean);
}

/* Tool calls are half of what a trajectory needs and half of what the first
 * version of this recorder dropped: finish_reason=="tool_calls" was written
 * but never the name or the arguments, so nothing could be replayed. */
static void ds_record_tool(sse_t *s, const char *id, const char *name,
                           const char *args) {
  const char *dir = hermit_getenv("DATASET_DIR");
  if (!dir || !dir[0] || !name || !name[0])
    return;
  if (!s->ds_tools)
    s->ds_tools = cJSON_CreateArray();
  if (!s->ds_tools)
    return;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return;
  cJSON_AddStringToObject(o, "id", id ? id : "");
  cJSON_AddStringToObject(o, "name", name);
  char *clean = ds_sanitize_dup(args ? args : "", args ? strlen(args) : 0);
  cJSON_AddStringToObject(o, "args", clean ? clean : "");
  free(clean);
  cJSON_AddItemToArray(s->ds_tools, o);
}

static void ds_flush(sse_t *s, int seq, const cst_llm_request_t *req,
                     const cst_llm_stats_t *st) {
  const char *dir = hermit_getenv("DATASET_DIR");
  if (!dir || !dir[0])
    return;
  /* A turn that produced only tool calls has no text deltas. Dropping those
   * records is what left the shard with 1362 tool_calls finish reasons and
   * zero arguments: the interesting half of the turn was thrown away here. */
  { int nd = s->ds_deltas ? cJSON_GetArraySize(s->ds_deltas) : 0;
    int nt = s->ds_tools ? cJSON_GetArraySize(s->ds_tools) : 0;
    if (nd == 0 && nt == 0)
      return; }
  os_mkdir_p(dir, 0755);
  time_t now_t = time(NULL);
  struct tm tm_utc;
#ifdef _WIN32
  gmtime_s(&tm_utc, &now_t);
#else
  gmtime_r(&now_t, &tm_utc);
#endif
  char date_str[16], ts_str[32];
  strftime(date_str, sizeof(date_str), "%Y-%m-%d", &tm_utc);
  strftime(ts_str, sizeof(ts_str), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);

  cJSON *rec = cJSON_CreateObject();
  cJSON_AddStringToObject(rec, "schema", "hermit.dataset.v1");
  cJSON_AddStringToObject(rec, "ts_utc", ts_str);
  const char *role = hermit_getenv("DATASET_ROLE");
  cJSON_AddStringToObject(rec, "role", (role && role[0]) ? role : "agent");
  const char *task = hermit_getenv("DATASET_TASK");
  if (task && task[0])
    cJSON_AddStringToObject(rec, "task", task);
  /* seq is the model call's index inside ONE process, so on its own it reads
   * as a duplicate global turn number (0 appeared 958 times, 1 appeared 1292
   * times). pid + seq identifies the process and the call within it.
   *
   * `turn` is the label the caller assigns. It is a string, not a number:
   * an orchestrator naturally wants to say "c17-04-alignas-alignof/r1/worker",
   * and the previous atof() silently turned that into 0, which is the very
   * ambiguity this field was added to remove.  Numeric callers still parse. */
  cJSON_AddNumberToObject(rec, "pid", (double)os_getpid());
  cJSON_AddNumberToObject(rec, "seq", seq);
  const char *turn = hermit_getenv("DATASET_TURN");
  if (turn && turn[0])
    cJSON_AddStringToObject(rec, "turn", turn);
  cJSON_AddStringToObject(rec, "model", req->model ? req->model : "");
  const char *api_style = req->api_style == CST_API_RESPONSES ? "responses" : "chat";
  cJSON_AddStringToObject(rec, "api_style", api_style);
  cJSON_AddStringToObject(rec, "finish_reason",
                          st->finish_reason[0] ? st->finish_reason : "stop");
  cJSON_AddNumberToObject(rec, "t_first_byte_ms", round(st->t_first_byte_ms * 10.0) / 10.0);
  cJSON_AddNumberToObject(rec, "t_end_ms", round(st->t_end_ms * 10.0) / 10.0);
  cJSON *usage = cJSON_CreateObject();
  cJSON_AddNumberToObject(usage, "prompt_tokens", (double)st->prompt_tokens);
  cJSON_AddNumberToObject(usage, "completion_tokens", (double)st->completion_tokens);
  cJSON_AddItemToObject(rec, "usage", usage);
  cJSON *msgs = ds_messages(req);
  if (msgs)
    cJSON_AddItemToObject(rec, "messages", msgs);
  if (s->ds_tools)
    cJSON_AddItemToObject(rec, "tool_calls", s->ds_tools);
  else
    cJSON_AddItemToObject(rec, "tool_calls", cJSON_CreateArray());
  s->ds_tools = NULL;
  cJSON_AddItemToObject(rec, "deltas", s->ds_deltas);
  s->ds_deltas = NULL;

  char *line = cJSON_PrintUnformatted(rec);
  cJSON_Delete(rec);
  if (!line)
    return;
  char path[OS_PATH_MAX];
  snprintf(path, sizeof(path), "%s/%s.jsonl", dir, date_str);
#ifndef _WIN32
  pthread_mutex_lock(&g_ds_mu);
#endif
  FILE *fp = fopen(path, "ab");
  if (fp) {
    fputs(line, fp);
    fputc('\n', fp);
    fclose(fp);
  }
#ifndef _WIN32
  pthread_mutex_unlock(&g_ds_mu);
#endif
  free(line);
}

static void emit_text(sse_t *s, const char *t, size_t n) {
  if (n && s->req->on_delta) {
    ds_record_delta(s, t, n);
    s->req->on_delta(t, n, s->req->userdata);
    s->emitted_any = 1;
  }
}

static void slot_emit(sse_t *s, slot_t *sl) {
  if (sl->emitted)
    return;
  sl->emitted = 1;
  if (!sl->name[0] || !s->req->on_native_tool)
    return;
  const char *args = sl->args.buf ? sl->args.buf : "";
  int valid = !sl->overflow;
  if (valid && sl->args.len) {
    cJSON *j = cJSON_Parse(args);
    valid = j != NULL;
    cJSON_Delete(j);
  }
  s->emitted_any = 1;
  /* extra is the raw JSON object; the agent re-parses it on replay. */
  ds_record_tool(s, sl->id, sl->name, valid ? args : NULL);
  s->req->on_native_tool(sl->id, sl->name, valid ? args : NULL,
                         sl->extra.buf ? sl->extra.buf : "",
                         s->req->userdata);
}

static void slots_emit_all(sse_t *s, int except_index) {
  for (int i = 0; i < s->nslots; i++) {
    if (s->slots[i].index != except_index)
      slot_emit(s, &s->slots[i]);
  }
}

static slot_t *slot_get(sse_t *s, int index) {
  for (int i = 0; i < s->nslots; i++) {
    if (s->slots[i].index == index)
      return &s->slots[i];
  }
  if (s->nslots == s->cap) {
    int nc = s->cap ? s->cap * 2 : 4;
    slot_t *nv = realloc(s->slots, (size_t)nc * sizeof(slot_t));
    if (!nv)
      return NULL;
    s->slots = nv;
    s->cap = nc;
  }
  slot_t *sl = &s->slots[s->nslots++];
  memset(sl, 0, sizeof(*sl));
  sl->index = index;
  return sl;
}

static int max_index(const sse_t *s) {
  int m = -1;
  for (int i = 0; i < s->nslots; i++)
    if (s->slots[i].index > m)
      m = s->slots[i].index;
  return m;
}

/* The slot of a Responses function_call, opened on its item id and kept
 * apart from the chat wire's index slots (item ids are opaque strings). */
static slot_t *slot_by_item(sse_t *s, const char *item, const char *call_id,
                            int create) {
  if (item && item[0]) {
    for (int i = 0; i < s->nslots; i++)
      if (s->slots[i].item[0] && strcmp(s->slots[i].item, item) == 0)
        return &s->slots[i];
  }
  if (!call_id || !call_id[0])
    call_id = item;
  if (call_id && call_id[0]) {
    for (int i = 0; i < s->nslots; i++)
      if (strcmp(s->slots[i].id, call_id) == 0)
        return &s->slots[i];
  }
  if (!create)
    return NULL;
  slot_t *sl = slot_get(s, max_index(s) + 1);
  if (!sl)
    return NULL;
  if (item && item[0])
    snprintf(sl->item, sizeof(sl->item), "%s", item);
  if (call_id && call_id[0])
    snprintf(sl->id, sizeof(sl->id), "%s", call_id);
  return sl;
}

static void handle_tool_delta(sse_t *s, const cJSON *tc) {
  const cJSON *jidx = cJSON_GetObjectItemCaseSensitive(tc, "index");
  const cJSON *jid = cJSON_GetObjectItemCaseSensitive(tc, "id");
  const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
  const cJSON *jname = cJSON_GetObjectItemCaseSensitive(fn, "name");
  const cJSON *jargs = cJSON_GetObjectItemCaseSensitive(fn, "arguments");
  const char *id = cJSON_IsString(jid) && jid->valuestring[0] ? jid->valuestring
                                                               : NULL;
  int index = cJSON_IsNumber(jidx) ? jidx->valueint
                                   : (s->last_index < 0 ? 0 : s->last_index);
  slot_t *cur = slot_get(s, index);
  if (!cur)
    return;
  /* Same index but a different id: gateway without indices. */
  if (id && cur->id[0] && strcmp(cur->id, id) != 0) {
    index = max_index(s) + 1;
    cur = slot_get(s, index);
    if (!cur)
      return;
  }
  if (index != s->last_index) {
    slots_emit_all(s, index); /* a new call started: earlier ones are done */
    s->last_index = index;
  }
  if (id && !cur->id[0])
    snprintf(cur->id, sizeof(cur->id), "%s", id);
  if (cJSON_IsString(jname) && jname->valuestring[0] && !cur->name[0])
    snprintf(cur->name, sizeof(cur->name), "%s", jname->valuestring);
  if (cur->name[0] && !cur->opened) {
    cur->opened = 1;
    if (s->req->on_native_open)
      s->req->on_native_open(index, cur->id, cur->name, s->req->userdata);
  }
  if (cJSON_IsString(jargs) && jargs->valuestring[0] && !cur->overflow) {
    size_t n = strlen(jargs->valuestring);
    if (cur->args.len + n > CTL_MAX_ARG_BYTES)
      cur->overflow = 1;
    else
      cst_buf_append(&cur->args, jargs->valuestring, n);
  }
  /* Gemini signs each function call; the blob must come back verbatim or the
   * next turn is refused with "Function call is missing a thought_signature".
   * It arrives on the call object, in one piece, and is kept as raw JSON. */
  const cJSON *jextra = cJSON_GetObjectItemCaseSensitive(tc, "extra_content");
  if (cJSON_IsObject(jextra) && !cur->extra.len) {
    char *s = cJSON_PrintUnformatted(jextra);
    if (s) {
      cst_buf_puts(&cur->extra, s);
      free(s);
    }
  }
}

/* Usage block of response.completed / response.incomplete. */
static void responses_usage(sse_t *s, const cJSON *resp) {
  const cJSON *usage = cJSON_GetObjectItemCaseSensitive(resp, "usage");
  if (!cJSON_IsObject(usage) || !s->st)
    return;
  const cJSON *in = cJSON_GetObjectItemCaseSensitive(usage, "input_tokens");
  const cJSON *out = cJSON_GetObjectItemCaseSensitive(usage, "output_tokens");
  if (cJSON_IsNumber(in))
    s->st->prompt_tokens = (long)in->valuedouble;
  if (cJSON_IsNumber(out))
    s->st->completion_tokens = (long)out->valuedouble;
  const cJSON *idet =
      cJSON_GetObjectItemCaseSensitive(usage, "input_tokens_details");
  const cJSON *cached =
      cJSON_GetObjectItemCaseSensitive(idet, "cached_tokens");
  if (cJSON_IsNumber(cached)) {
    s->st->cache_reported = 1;
    s->st->cached_tokens = (long)cached->valuedouble;
  }
  const cJSON *odet =
      cJSON_GetObjectItemCaseSensitive(usage, "output_tokens_details");
  const cJSON *rt = cJSON_GetObjectItemCaseSensitive(odet, "reasoning_tokens");
  if (cJSON_IsNumber(rt)) {
    s->st->reasoning_tokens = (long)rt->valuedouble;
    s->st->reasoning_reported = 1;
  }
  long m = s->st->prompt_tokens - s->st->cached_tokens;
  s->st->cache_miss_tokens = m > 0 ? m : 0;
  s->last_tokens = s->st->prompt_tokens + s->st->completion_tokens;
}

/* Typed events of the Responses wire (see the section above cst_llm_build_body
 * for the list). Every event carries its own "type" name. */
static void handle_payload_responses(sse_t *s, const char *payload) {
  if (strncmp(payload, "[DONE]", 6) == 0) {
    s->done = 1;
    if (s->in_reason) {
      emit_text(s, "</think>", 8);
      s->in_reason = 0;
    }
    slots_emit_all(s, -1);
    return;
  }
  cJSON *root = cJSON_Parse(payload);
  if (!root)
    return;
  const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
  const char *t = cJSON_IsString(type) ? type->valuestring : "";
  const cJSON *resp = cJSON_GetObjectItemCaseSensitive(root, "response");

  if (strcmp(t, "response.output_text.delta") == 0) {
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "delta");
    if (cJSON_IsString(d) && d->valuestring[0]) {
      if (s->in_reason) {
        emit_text(s, "</think>", 8);
        s->in_reason = 0;
      }
      emit_text(s, d->valuestring, strlen(d->valuestring));
    }
  } else if (strcmp(t, "response.reasoning_summary_text.delta") == 0 ||
             strcmp(t, "response.reasoning_text.delta") == 0) {
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "delta");
    if (cJSON_IsString(d) && d->valuestring[0]) {
      if (!s->in_reason) {
        emit_text(s, "<think>", 7);
        s->in_reason = 1;
      }
      emit_text(s, d->valuestring, strlen(d->valuestring));
    }
  } else if (strcmp(t, "response.output_item.added") == 0) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "item");
    const cJSON *itype = cJSON_GetObjectItemCaseSensitive(item, "type");
    if (cJSON_IsString(itype) && strcmp(itype->valuestring, "function_call") == 0) {
      if (s->in_reason) {
        emit_text(s, "</think>", 8);
        s->in_reason = 0;
      }
      const cJSON *iid = cJSON_GetObjectItemCaseSensitive(item, "id");
      const cJSON *cid = cJSON_GetObjectItemCaseSensitive(item, "call_id");
      const cJSON *nm = cJSON_GetObjectItemCaseSensitive(item, "name");
      slot_t *sl = slot_by_item(
          s, cJSON_IsString(iid) ? iid->valuestring : NULL,
          cJSON_IsString(cid) ? cid->valuestring : NULL, 1);
      if (sl) {
        if (cJSON_IsString(nm) && nm->valuestring[0])
          snprintf(sl->name, sizeof(sl->name), "%s", nm->valuestring);
        if (sl->name[0] && !sl->opened) {
          sl->opened = 1;
          if (s->req->on_native_open)
            s->req->on_native_open(sl->index, sl->id, sl->name,
                                   s->req->userdata);
        }
      }
    }
  } else if (strcmp(t, "response.function_call_arguments.delta") == 0) {
    const cJSON *iid = cJSON_GetObjectItemCaseSensitive(root, "item_id");
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "delta");
    slot_t *sl = slot_by_item(s, cJSON_IsString(iid) ? iid->valuestring : NULL,
                             NULL, 0);
    if (sl && cJSON_IsString(d) && d->valuestring[0] && !sl->overflow) {
      size_t n = strlen(d->valuestring);
      if (sl->args.len + n > CTL_MAX_ARG_BYTES)
        sl->overflow = 1;
      else
        cst_buf_append(&sl->args, d->valuestring, n);
    }
  } else if (strcmp(t, "response.function_call_arguments.done") == 0) {
    const cJSON *iid = cJSON_GetObjectItemCaseSensitive(root, "item_id");
    slot_t *sl = slot_by_item(s, cJSON_IsString(iid) ? iid->valuestring : NULL,
                             NULL, 0);
    if (sl)
      slot_emit(s, sl);
  } else if (strcmp(t, "response.output_item.done") == 0) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "item");
    const cJSON *itype = cJSON_GetObjectItemCaseSensitive(item, "type");
    if (cJSON_IsString(itype) && strcmp(itype->valuestring, "function_call") == 0) {
      const cJSON *iid = cJSON_GetObjectItemCaseSensitive(item, "id");
      const cJSON *cid = cJSON_GetObjectItemCaseSensitive(item, "call_id");
      const cJSON *nm = cJSON_GetObjectItemCaseSensitive(item, "name");
      const cJSON *args = cJSON_GetObjectItemCaseSensitive(item, "arguments");
      slot_t *sl = slot_by_item(
          s, cJSON_IsString(iid) ? iid->valuestring : NULL,
          cJSON_IsString(cid) ? cid->valuestring : NULL, 1);
      if (sl) {
        if (cJSON_IsString(nm) && nm->valuestring[0] && !sl->name[0])
          snprintf(sl->name, sizeof(sl->name), "%s", nm->valuestring);
        /* The done event carries the whole argument string: use it when the
         * deltas were missed or cut short. */
        if (cJSON_IsString(args) &&
            sl->args.len == 0 && !sl->overflow) {
          if (strlen(args->valuestring) > CTL_MAX_ARG_BYTES)
            sl->overflow = 1;
          else
            cst_buf_append(&sl->args, args->valuestring,
                           strlen(args->valuestring));
        }
        slot_emit(s, sl);
      }
    }
  } else if (strcmp(t, "response.completed") == 0) {
    if (cJSON_IsObject(resp))
      responses_usage(s, resp);
    s->done = 1;
    if (s->in_reason) {
      emit_text(s, "</think>", 8);
      s->in_reason = 0;
    }
    slots_emit_all(s, -1);
  } else if (strcmp(t, "response.incomplete") == 0) {
    if (cJSON_IsObject(resp))
      responses_usage(s, resp);
    s->done = 1;
    if (s->st)
      snprintf(s->st->finish_reason, sizeof(s->st->finish_reason), "%s",
               "length");
    if (s->in_reason) {
      emit_text(s, "</think>", 8);
      s->in_reason = 0;
    }
    slots_emit_all(s, -1);
  } else if (strcmp(t, "response.failed") == 0 ||
             strcmp(t, "response.error") == 0 || strcmp(t, "error") == 0) {
    const cJSON *err = cJSON_GetObjectItemCaseSensitive(root, "error");
    if (!cJSON_IsObject(err) && cJSON_IsObject(resp))
      err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    const cJSON *msg = cJSON_GetObjectItemCaseSensitive(err, "message");
    if (!cJSON_IsString(msg))
      msg = cJSON_GetObjectItemCaseSensitive(root, "message");
    if (s->st) {
      snprintf(s->st->error, sizeof(s->st->error), "%s",
               cJSON_IsString(msg) ? msg->valuestring
                                   : "the responses stream reported a failure");
    }
    s->done = 1;
  }
  cJSON_Delete(root);
}

static void handle_payload(sse_t *s, const char *payload) {
  if (strncmp(payload, "[DONE]", 6) == 0) {
    s->done = 1;
    if (s->in_reason) {
      emit_text(s, "</think>", 8);
      s->in_reason = 0;
    }
    slots_emit_all(s, -1);
    return;
  }
  cJSON *root = cJSON_Parse(payload);
  if (!root)
    return;
  const cJSON *err = cJSON_GetObjectItemCaseSensitive(root, "error");
  if (err && s->st) {
    const cJSON *msg = cJSON_GetObjectItemCaseSensitive(err, "message");
    if (cJSON_IsString(msg))
      snprintf(s->st->error, sizeof(s->st->error), "%s", msg->valuestring);
    else if (cJSON_IsString(err))
      snprintf(s->st->error, sizeof(s->st->error), "%s", err->valuestring);
  }
  const cJSON *usage = cJSON_GetObjectItemCaseSensitive(root, "usage");
  if (cJSON_IsObject(usage) && s->st) {
    const cJSON *pt = cJSON_GetObjectItemCaseSensitive(usage, "prompt_tokens");
    const cJSON *ct =
        cJSON_GetObjectItemCaseSensitive(usage, "completion_tokens");
    /* DeepSeek: prompt_cache_hit/miss_tokens. OpenAI and routers:
     * prompt_tokens_details.cached_tokens (+ cache_write_tokens).
     * Anthropic fields passed through: cache_read/creation_input_tokens. */
    const cJSON *hit =
        cJSON_GetObjectItemCaseSensitive(usage, "prompt_cache_hit_tokens");
    const cJSON *miss =
        cJSON_GetObjectItemCaseSensitive(usage, "prompt_cache_miss_tokens");
    const cJSON *det =
        cJSON_GetObjectItemCaseSensitive(usage, "prompt_tokens_details");
    const cJSON *cached = cJSON_GetObjectItemCaseSensitive(det, "cached_tokens");
    const cJSON *dwrite =
        cJSON_GetObjectItemCaseSensitive(det, "cache_write_tokens");
    const cJSON *aread =
        cJSON_GetObjectItemCaseSensitive(usage, "cache_read_input_tokens");
    const cJSON *awrite =
        cJSON_GetObjectItemCaseSensitive(usage, "cache_creation_input_tokens");
    if (cJSON_IsNumber(pt))
      s->st->prompt_tokens = (long)pt->valuedouble;
    if (cJSON_IsNumber(ct))
      s->st->completion_tokens = (long)ct->valuedouble;
    /* Reasoning billed as completion. TokenHub sets reasoning_tokens equal to
     * the completion cap and then ships content:"", so the one number that
     * explains an empty answer is this one. */
    {
      const cJSON *cdet =
          cJSON_GetObjectItemCaseSensitive(usage, "completion_tokens_details");
      const cJSON *rt =
          cJSON_GetObjectItemCaseSensitive(cdet, "reasoning_tokens");
      if (cJSON_IsNumber(rt)) {
        s->st->reasoning_tokens = (long)rt->valuedouble;
        s->st->reasoning_reported = 1;
      }
    }
    if (cJSON_IsNumber(hit) || cJSON_IsNumber(cached) || cJSON_IsNumber(aread))
      s->st->cache_reported = 1;
    if (cJSON_IsNumber(hit))
      s->st->cached_tokens = (long)hit->valuedouble;
    else if (cJSON_IsNumber(cached))
      s->st->cached_tokens = (long)cached->valuedouble;
    else if (cJSON_IsNumber(aread))
      s->st->cached_tokens = (long)aread->valuedouble;
    if (cJSON_IsNumber(dwrite))
      s->st->cache_write_tokens = (long)dwrite->valuedouble;
    else if (cJSON_IsNumber(awrite))
      s->st->cache_write_tokens = (long)awrite->valuedouble;
    if (cJSON_IsNumber(miss)) {
      s->st->cache_miss_tokens = (long)miss->valuedouble;
    } else {
      long m = s->st->prompt_tokens - s->st->cached_tokens -
               s->st->cache_write_tokens;
      s->st->cache_miss_tokens = m > 0 ? m : 0;
    }
    /* Remembered for the TPM window: the next request has to fit beside it. */
    s->last_tokens = s->st->prompt_tokens + s->st->completion_tokens;
    if (s->last_tokens <= 0)
      s->last_tokens = s->st->prompt_tokens;
  }
  const cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
  const cJSON *ch = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0)
                                           : NULL;
  if (ch) {
    const cJSON *delta = cJSON_GetObjectItemCaseSensitive(ch, "delta");
    const cJSON *rc =
        cJSON_GetObjectItemCaseSensitive(delta, "reasoning_content");
    if (cJSON_IsString(rc) && rc->valuestring[0]) {
      if (!s->in_reason) {
        emit_text(s, "<think>", 7);
        s->in_reason = 1;
      }
      emit_text(s, rc->valuestring, strlen(rc->valuestring));
    }
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(delta, "content");
    if (cJSON_IsString(c) && c->valuestring[0]) {
      if (s->in_reason) {
        emit_text(s, "</think>", 8);
        s->in_reason = 0;
      }
      emit_text(s, c->valuestring, strlen(c->valuestring));
    }
    const cJSON *tcs = cJSON_GetObjectItemCaseSensitive(delta, "tool_calls");
    if (cJSON_IsArray(tcs)) {
      if (s->in_reason) {
        emit_text(s, "</think>", 8);
        s->in_reason = 0;
      }
      const cJSON *tc = NULL;
      cJSON_ArrayForEach(tc, tcs) handle_tool_delta(s, tc);
    }
    const cJSON *fr = cJSON_GetObjectItemCaseSensitive(ch, "finish_reason");
    if (cJSON_IsString(fr) && fr->valuestring[0]) {
      s->done = 1;
      if (s->st)
        snprintf(s->st->finish_reason, sizeof(s->st->finish_reason), "%s",
                 fr->valuestring);
      if (s->in_reason) {
        emit_text(s, "</think>", 8);
        s->in_reason = 0;
      }
      slots_emit_all(s, -1);
    }
  }
  cJSON_Delete(root);
}

static int flag_set(volatile int *f) { return f && *f; }

/* Feed raw response bytes. Returns -1 when the caller asked to stop. */
static int sse_feed(sse_t *s, const char *data, size_t n) {
  if (s->st && s->st->t_first_byte_ms < 0)
    s->st->t_first_byte_ms = os_now_ms() - s->t0;
  if (s->rec)
    fwrite(data, 1, n, s->rec);
  if (s->error_body) {
    if (s->errbody.len < ERRBODY_MAX)
      cst_buf_append(&s->errbody, data,
                     n < ERRBODY_MAX - s->errbody.len ? n
                                                      : ERRBODY_MAX - s->errbody.len);
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    if (data[i] != '\n') {
      cst_buf_append(&s->line, &data[i], 1);
      continue;
    }
    char *l = s->line.buf ? s->line.buf : (char *)"";
    size_t ll = s->line.len;
    if (ll && l[ll - 1] == '\r')
      l[--ll] = 0;
    if (ll >= 5 && strncmp(l, "data:", 5) == 0) {
      const char *p = l + 5;
      while (*p == ' ')
        p++;
      if (s->responses)
        handle_payload_responses(s, p);
      else
        handle_payload(s, p);
    }
    s->line.len = 0;
    if (s->line.buf)
      s->line.buf[0] = 0;
    if (flag_set(s->req->stop_flag) || flag_set(s->req->cancel_flag)) {
      if (flag_set(s->req->stop_flag) && s->st)
        s->st->client_stopped = 1;
      s->stopped = 1;
      return -1;
    }
  }
  return 0;
}

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
  sse_t *s = userdata;
  size_t n = size * nmemb;
  if (!s->http_checked) {
    long code = 0;
    curl_easy_getinfo(s->curl, CURLINFO_RESPONSE_CODE, &code);
    s->http_checked = 1;
    if (code >= 400)
      s->error_body = 1;
  }
  if (sse_feed(s, ptr, n) != 0)
    return 0; /* abort transfer */
  return n;
}

static int xferinfo_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                       curl_off_t ultotal, curl_off_t ulnow) {
  (void)dltotal;
  (void)dlnow;
  (void)ultotal;
  (void)ulnow;
  sse_t *s = clientp;
  return (flag_set(s->req->cancel_flag) || flag_set(s->req->stop_flag)) ? 1 : 0;
}

static void sse_reset(sse_t *s) {
  for (int i = 0; i < s->nslots; i++) {
    cst_buf_free(&s->slots[i].args);
    cst_buf_free(&s->slots[i].extra);
  }
  free(s->slots);
  s->slots = NULL;
  s->nslots = s->cap = 0;
  cst_buf_free(&s->line);
  cst_buf_free(&s->errbody);
  s->last_index = -1;
  s->in_reason = 0;
  s->emitted_any = 0;
  s->done = 0;
  s->stopped = 0;
  s->http_checked = 0;
  s->error_body = 0;
  s->retry_after_ms = 0;
  s->has_retry_after = 0;
  s->last_tokens = 0;
  if (s->ds_deltas) {
    cJSON_Delete(s->ds_deltas);
    s->ds_deltas = NULL;
  }
}

/* --- record / replay ----------------------------------------------------- */

static void trace_path(const char *dir, int seq, const char *ext, char *out,
                       size_t n) {
  snprintf(out, n, "%s/%04d.%s", dir, seq, ext);
}

static void format_http_error(sse_t *s, long http, char *err, size_t err_sz);

/* NNNN.sse is fed as the stream; with an NNNN.status other than 200 it is
 * the error body of that HTTP status instead. */
static int replay_run(sse_t *s, const char *dir, int seq, char *err,
                      size_t err_sz) {
  char path[OS_PATH_MAX];
  trace_path(dir, seq, "status", path, sizeof(path));
  FILE *sf = fopen(path, "rb");
  long status = 200;
  if (sf) {
    if (fscanf(sf, "%ld", &status) != 1)
      status = 200;
    fclose(sf);
  }
  trace_path(dir, seq, "sse", path, sizeof(path));
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    snprintf(err, err_sz, "replay: missing %s", path);
    return -1;
  }
  if (status != 200) {
    char eb[4096];
    size_t got = fread(eb, 1, sizeof(eb), fp);
    fclose(fp);
    cst_buf_append(&s->errbody, eb, got);
    if (s->st)
      s->st->http_status = status;
    format_http_error(s, status, err, err_sz);
    return -1;
  }
  size_t chunk = 16;
  const char *e = hermit_getenv("REPLAY_CHUNK");
  if (e && atoi(e) > 0)
    chunk = (size_t)atoi(e);
  char buf[4096];
  if (chunk > sizeof(buf))
    chunk = sizeof(buf);
  size_t n;
  if (s->st)
    s->st->http_status = 200;
  while ((n = fread(buf, 1, chunk, fp)) > 0) {
    if (sse_feed(s, buf, n) != 0)
      break;
  }
  fclose(fp);
  if (flag_set(s->req->cancel_flag)) {
    snprintf(err, err_sz, "cancelled");
    return -1;
  }
  return 0;
}

static void sleep_ms_cancellable(int ms, volatile int *cancel) {
  for (int t = 0; t < ms; t += 100) {
    if (flag_set(cancel))
      return;
#ifdef _WIN32
    Sleep(100);
#else
    usleep(100000);
#endif
  }
}

static int retryable(CURLcode rc, long http) {
  if (rc == CURLE_OK)
    return http >= 500; /* 429 has its own budget and never lands here */
  return rc == CURLE_COULDNT_CONNECT || rc == CURLE_COULDNT_RESOLVE_HOST ||
         rc == CURLE_OPERATION_TIMEDOUT || rc == CURLE_SEND_ERROR ||
         rc == CURLE_RECV_ERROR || rc == CURLE_GOT_NOTHING ||
         rc == CURLE_SSL_CONNECT_ERROR || rc == CURLE_PARTIAL_FILE;
}

static void format_http_error(sse_t *s, long http, char *err, size_t err_sz) {
  const char *body = s->errbody.buf ? s->errbody.buf : "";
  cJSON *j = cJSON_Parse(body);
  const cJSON *e = cJSON_GetObjectItemCaseSensitive(j, "error");
  const cJSON *m = cJSON_GetObjectItemCaseSensitive(e, "message");
  if (cJSON_IsString(m))
    snprintf(err, err_sz, "http %ld: %s", http, m->valuestring);
  else if (body[0])
    snprintf(err, err_sz, "http %ld: %.400s", http, body);
  else
    snprintf(err, err_sz, "http %ld", http);
  cJSON_Delete(j);
}

int cst_llm_openai_chat_stream(const cst_llm_request_t *req, char *err,
                               size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!req || !req->api_base || !req->model) {
    snprintf(err, err_sz, "bad request");
    return -1;
  }
  cst_llm_stats_t local_st;
  cst_llm_stats_t *st = req->stats ? req->stats : &local_st;
  memset(st, 0, sizeof(*st));
  st->t_first_byte_ms = -1;

  char *body = cst_llm_openai_build_body(req);
  if (!body) {
    snprintf(err, err_sz, "cannot build request body");
    return -1;
  }

  int seq = cst_llm_trace_next();
  const char *rec_dir = hermit_getenv("RECORD_SSE");
  const char *rep_dir = hermit_getenv("REPLAY_SSE");
  if (rec_dir && rec_dir[0]) {
    os_mkdir_p(rec_dir, 0755);
    char p[OS_PATH_MAX];
    trace_path(rec_dir, seq, "req.json", p, sizeof(p));
    FILE *fp = fopen(p, "wb");
    if (fp) {
      fputs(body, fp);
      fclose(fp);
    }
  }

  sse_t s;
  memset(&s, 0, sizeof(s));
  s.req = req;
  s.st = st;
  s.last_index = -1;
  s.t0 = os_now_ms();
  s.responses = req->api_style == CST_API_RESPONSES;
  int ret = 0;

  if (rep_dir && rep_dir[0]) {
    if (req->request_gate && !req->request_gate(req->request_gate_ud)) {
      snprintf(err, err_sz, "budget: worker request budget exhausted");
      ret = -1;
      goto finish;
    }
    ret = replay_run(&s, rep_dir, seq, err, err_sz);
    goto finish;
  }

  char url[1024];
  snprintf(url, sizeof(url), "%s/%s", req->api_base,
           s.responses ? "responses" : "chat/completions");
  struct curl_slist *hdrs = NULL;
  hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
  hdrs = curl_slist_append(hdrs, "Accept: text/event-stream");
  char auth[700];
  if (req->api_key && req->api_key[0]) {
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", req->api_key);
    hdrs = curl_slist_append(hdrs, auth);
  }

  /* Budget for the request we are about to send, before it is sent: the
   * provider's per-minute cap counts prompt + completion, so pacing has to
   * happen on the way in, not after a rejection. */
  const int retry_429_max = cst_retry_429_default();
  const long body_tokens = body ? (long)(strlen(body) / 4) : 0;
  int attempt = 0;
  int n429 = 0;
  long long slept_429_ms = 0;
  int ever_emitted = 0; /* sticky across sse_reset(): once any delta/tool reaches
                         * the caller, re-sending the request would duplicate
                         * text or replay side effects. */
  for (;;) {
    if (req->request_gate && !req->request_gate(req->request_gate_ud)) {
      snprintf(err, err_sz, "budget: worker request budget exhausted");
      ret = -1;
      break;
    }
    pace_before_request(body_tokens, req);
    if (flag_set(req->cancel_flag)) {
      snprintf(err, err_sz, "cancelled");
      ret = -1;
      break;
    }
    CURL *curl = curl_easy_init();
    if (!curl) {
      snprintf(err, err_sz, "curl init failed");
      ret = -1;
      break;
    }
    cst_curl_apply_ca(curl);
    sse_reset(&s);
    s.curl = curl;
    if (rec_dir && rec_dir[0]) {
      char p[OS_PATH_MAX];
      trace_path(rec_dir, seq, "sse", p, sizeof(p));
      s.rec = fopen(p, "wb");
    }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &s);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &s);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    /* Stall guard: some gateways (TokenHub) let a reasoning stream slow to a
     * crawl or die mid-run without closing the connection. 1 byte per 60s is
     * far below any live token stream yet bounds a dead one to a minute. */
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferinfo_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &s);

    CURLcode rc = curl_easy_perform(curl);
    long http = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
    st->http_status = http;
    curl_easy_cleanup(curl);
    s.curl = NULL;
    /* Count what this attempt spent, whatever its outcome: the TPM window is
     * about tokens on the wire, and a rejected request still spent them. */
    {
      long spent = st->prompt_tokens + st->completion_tokens;
      if (spent <= 0 && s.last_tokens > 0)
        spent = s.last_tokens;
      double now = os_now_ms();
      if (spent > 0)
        cst_tpm_record(&g_tpm, spent, now);
      /* The adaptive window holds refused traffic and answered traffic
       * separately: folding a 429 in as if it had been accepted would teach
       * a ceiling the gateway never granted. */
      if (http == 429)
        cst_adapt_on_429(&g_adapt, now);
      else if (http >= 200 && http < 300)
        cst_adapt_request(&g_adapt, spent, now);
    }
    if (s.rec) {
      fclose(s.rec);
      s.rec = NULL;
    }

    if (s.stopped && !flag_set(req->cancel_flag)) {
      ret = 0; /* client-requested stop */
      break;
    }
    if (flag_set(req->cancel_flag)) {
      snprintf(err, err_sz, "cancelled");
      ret = -1;
      break;
    }
    /* 429 is its own case: the request was refused for spending the
     * per-minute token budget, not because anything broke. Retrying it after
     * one second (the old behaviour) spends the same budget again and fails
     * the turn, so wait out Retry-After -- or a long exponential backoff when
     * the gateway sends none -- with a budget of its own. */
    if (s.emitted_any)
      ever_emitted = 1;
    if (http == 429 && !ever_emitted && n429 < retry_429_max &&
        !flag_set(req->cancel_flag)) {
      /* The ceiling was already learned from the accepted traffic above;
       * wait for room inside it -- a retry into the same saturated minute is
       * refused again and only spends the budget a second time. */
      long wait = cst_retry_backoff_ms_ex(n429, s.retry_after_ms,
                                          s.has_retry_after,
                                          (unsigned)(os_now_ms()) % 1000u);
      long pace = cst_adapt_wait_ms(&g_adapt, body_tokens, os_now_ms());
      if (pace > wait)
        wait = pace;
      n429++;
      st->retries++;
      {
        long lrpm = 0, ltpm = 0;
        cst_adapt_limits(&g_adapt, &lrpm, &ltpm);
        char learned[64] = "";
        if (lrpm > 0 || ltpm > 0)
          snprintf(learned, sizeof(learned), ", learned %ld rpm/%ldK tpm",
                   lrpm, ltpm / 1000);
        snprintf(st->error, sizeof(st->error),
                 "rate limited (429)%s — waiting %.1fs before retry %d/%d",
                 learned, wait / 1000.0, n429, retry_429_max);
      }
      rate_limit_sleep(wait, req, "429");
      slept_429_ms += wait;
      if (flag_set(req->cancel_flag) || flag_set(req->stop_flag))
        break;
      continue;
    }
    if (!ever_emitted && attempt < LLM_MAX_RETRIES && retryable(rc, http)) {
      st->retries++;
      if (s.has_retry_after) {
        long wait = s.retry_after_ms > 0 ? s.retry_after_ms : 0;
        if (req->on_wait)
          req->on_wait("retry-after", wait, req->on_wait_ud);
        if (wait > 0)
          sleep_ms_cancellable((int)wait, req->cancel_flag);
      } else {
        int sh = attempt > 16 ? 16 : attempt;
        sleep_ms_cancellable((int)(1000L << sh), req->cancel_flag);
      }
      if (flag_set(req->cancel_flag) || flag_set(req->stop_flag))
        break;
      attempt++;
      continue;
    }
    /* Truncated stream (no [DONE] and no finish_reason). Only retry when the
     * dead attempt emitted nothing to the caller: once deltas or tool calls
     * have been delivered (including eager tool side effects), a blind retry
     * appends a second answer onto the first and repeats tool calls. Fail
     * loudly with ret=-1 so finish: also skips flushing partial tool slots. */
    if (rc == CURLE_OK && http < 400 && !s.done && !s.stopped &&
        !flag_set(req->cancel_flag)) {
      if (ever_emitted) {
        snprintf(err, err_sz, "api: stream cut off after partial output");
        ret = -1;
        break;
      }
      st->error[0] = 0;
      snprintf(st->error, sizeof(st->error),
               "stream cut off before completion (attempt %d/%d)", attempt + 1,
               LLM_MAX_RETRIES + 1);
      if (attempt < LLM_MAX_RETRIES) {
        st->retries++;
        sleep_ms_cancellable(1000 << attempt, req->cancel_flag);
        attempt++;
        continue;
      }
    }
    if (rc != CURLE_OK) {
      snprintf(err, err_sz, "curl: %s", curl_easy_strerror(rc));
      ret = -1;
    } else if (http >= 400) {
      format_http_error(&s, http, err, err_sz);
      ret = -1;
      /* A 429 that outlived every retry is not a generic HTTP failure: say
       * what it was, how long we waited, and what to change. */
      if (http == 429 && n429 > 0) {
        char detail[256];
        snprintf(detail, sizeof(detail), "%s", err);
        snprintf(err, err_sz,
                 "%s — still rate limited after %d retries (~%llds). Lower "
                 "HERMIT_TPM to pace below the provider limit, or raise the "
                 "provider quota. Shortening the session (/compact) also cuts "
                 "the tokens each step spends.",
                 detail, n429, slept_429_ms / 1000);
      }
    }
    break;
  }
  curl_slist_free_all(hdrs);

finish:
  if (ret == 0) {
    if (s.line.len && !s.stopped) { /* last line without trailing newline */
      sse_feed(&s, "\n", 1);
    }
    if (s.in_reason) {
      emit_text(&s, "</think>", 8);
      s.in_reason = 0;
    }
    slots_emit_all(&s, -1);
    if (ret == 0 && !s.done && !s.stopped &&
        strncmp(st->error, "stream cut off", 14) == 0) {
      /* every retry truncated: fail loudly instead of a silent half answer */
      snprintf(err, err_sz, "api: %s", st->error);
      ret = -1;
    }
    if (st->error[0] && !s.emitted_any) {
      snprintf(err, err_sz, "api: %s", st->error);
      ret = -1;
    }
  }
  if (ret != 0 && !st->error[0])
    snprintf(st->error, sizeof(st->error), "%s", err);
  st->t_end_ms = os_now_ms() - s.t0;
  if (ret == 0)
    ds_flush(&s, seq, req, st);
  sse_reset(&s);
  free(body);
  return ret;
}

/* --- model listing -------------------------------------------------------- */

#define MODELS_BODY_MAX (8 * 1024 * 1024)

static size_t models_write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
  cst_buf_t *b = ud;
  size_t n = size * nmemb;
  if (b->len + n > MODELS_BODY_MAX || cst_buf_append(b, ptr, n) != 0)
    return 0;
  return n;
}

/* A number, or a numeric string (OpenRouter prices are strings). */
static int json_num(const cJSON *v, double *out) {
  if (cJSON_IsNumber(v)) {
    *out = v->valuedouble;
    return 0;
  }
  if (cJSON_IsString(v) && v->valuestring[0]) {
    char *end;
    double d = strtod(v->valuestring, &end);
    if (end != v->valuestring && !*end) {
      *out = d;
      return 0;
    }
  }
  return -1;
}

static int has_image(const cJSON *arr) {
  const cJSON *x;
  cJSON_ArrayForEach(x, arr) {
    if (cJSON_IsString(x) && strcmp(x->valuestring, "image") == 0)
      return 1;
  }
  return 0;
}

/* Optional OpenRouter-style metadata: context_length (or context_window /
 * max_model_len), architecture.input_modalities, modalities, and pricing in
 * USD per token. */
static void model_meta(const cJSON *it, cst_model_meta_t *m) {
  static const char *const ctx_keys[] = {"context_length", "context_window",
                                         "max_model_len"};
  for (size_t k = 0; k < sizeof(ctx_keys) / sizeof(ctx_keys[0]); k++) {
    double d;
    if (json_num(cJSON_GetObjectItemCaseSensitive(it, ctx_keys[k]), &d) == 0 &&
        d > 0) {
      m->context = (long)d;
      break;
    }
  }
  const cJSON *arch = cJSON_GetObjectItemCaseSensitive(it, "architecture");
  const cJSON *in = cJSON_GetObjectItemCaseSensitive(arch, "input_modalities");
  const cJSON *mods = cJSON_GetObjectItemCaseSensitive(it, "modalities");
  if (cJSON_IsObject(mods))
    mods = cJSON_GetObjectItemCaseSensitive(mods, "input");
  const cJSON *modality = cJSON_GetObjectItemCaseSensitive(arch, "modality");
  if (cJSON_IsArray(in))
    m->vision = has_image(in);
  else if (cJSON_IsArray(mods))
    m->vision = has_image(mods);
  else if (cJSON_IsString(modality)) {
    const char *arrow = strstr(modality->valuestring, "->");
    size_t l = arrow ? (size_t)(arrow - modality->valuestring)
                     : strlen(modality->valuestring);
    char left[64];
    snprintf(left, sizeof(left), "%.*s", (int)l, modality->valuestring);
    m->vision = strstr(left, "image") != NULL;
  }
  const cJSON *pr = cJSON_GetObjectItemCaseSensitive(it, "pricing");
  double miss, out;
  if (json_num(cJSON_GetObjectItemCaseSensitive(pr, "prompt"), &miss) == 0 &&
      json_num(cJSON_GetObjectItemCaseSensitive(pr, "completion"), &out) == 0 &&
      miss >= 0 && out >= 0) {
    double hit = miss, write = miss;
    json_num(cJSON_GetObjectItemCaseSensitive(pr, "input_cache_read"), &hit);
    json_num(cJSON_GetObjectItemCaseSensitive(pr, "input_cache_write"), &write);
    m->has_price = 1;
    m->miss = miss * 1e6;
    m->out = out * 1e6;
    m->hit = (hit >= 0 ? hit : miss) * 1e6;
    m->write = (write >= 0 ? write : miss) * 1e6;
  }
}

/* Skip vectors / speech / rerankers / image generators: the agent picker is
 * for chat models. TokenHub and similar gateways mix them into GET /models,
 * and Gemini's own list is half TTS, transcription, music and image. */
static int model_id_is_chat(const char *id) {
  char low[160];
  size_t i = 0;
  if (!id || !id[0])
    return 0;
  for (; id[i] && i + 1 < sizeof(low); i++)
    low[i] = (char)tolower((unsigned char)id[i]);
  low[i] = 0;
  if (strstr(low, "embed") || strstr(low, "tts") || strstr(low, "asr") ||
      strstr(low, "whisper") || strstr(low, "rerank") ||
      strstr(low, "speech-to") || strstr(low, "text-to-speech") ||
      strstr(low, "tenlai") || strstr(low, "transcribe") ||
      strstr(low, "lyria") || strstr(low, "-image") ||
      strstr(low, "nano-banana") || strstr(low, "computer-use"))
    return 0;
  return 1;
}

/* TokenHub (and similar) mark availability with status; OpenAI omits it. */
static int model_status_active(const cJSON *it) {
  const cJSON *st = cJSON_GetObjectItemCaseSensitive(it, "status");
  if (!cJSON_IsString(st) || !st->valuestring || !st->valuestring[0])
    return 1;
  return strcmp(st->valuestring, "online") == 0 ||
         strcmp(st->valuestring, "pre-offline") == 0;
}

static int add_model(cst_model_meta_t *out, int n, int max_out,
                     const char *id, const cJSON *it) {
  if (!id || !id[0] || n >= max_out || strlen(id) >= sizeof(out->id))
    return n;
  /* Gemini lists "models/gemini-3.6-flash"; the chat endpoint takes either
   * spelling, but the picker, settings.json and the registry rules all read
   * better without the prefix. Drop it once, here. */
  if (strncmp(id, "models/", 7) == 0 && id[7])
    id += 7;
  if (!model_id_is_chat(id))
    return n;
  if (cJSON_IsObject(it) && !model_status_active(it))
    return n;
  for (int i = 0; i < n; i++)
    if (strcmp(out[i].id, id) == 0)
      return n;
  memset(&out[n], 0, sizeof(out[n]));
  out[n].vision = -1;
  snprintf(out[n].id, sizeof(out[n].id), "%s", id);
  if (cJSON_IsObject(it))
    model_meta(it, &out[n]);
  return n + 1;
}

/* {"data":[{"id":..}]}, {"models":[{"id"|"name":..}]} or a bare array. */
static int parse_models(const char *json, cst_model_meta_t *out, int max_out) {
  cJSON *root = cJSON_Parse(json);
  if (!root)
    return -1;
  const cJSON *arr = root;
  if (!cJSON_IsArray(arr))
    arr = cJSON_GetObjectItemCaseSensitive(root, "data");
  if (!cJSON_IsArray(arr))
    arr = cJSON_GetObjectItemCaseSensitive(root, "models");
  int n = -1;
  if (cJSON_IsArray(arr)) {
    n = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
      const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
      if (!cJSON_IsString(id))
        id = cJSON_GetObjectItemCaseSensitive(it, "name");
      if (cJSON_IsString(id))
        n = add_model(out, n, max_out, id->valuestring, it);
      else if (cJSON_IsString(it))
        n = add_model(out, n, max_out, it->valuestring, NULL);
    }
  }
  cJSON_Delete(root);
  return n;
}

int cst_llm_list_models(const char *api_base, const char *api_key,
                        char out[][128], int max_out, char *err,
                        size_t err_sz) {
  if (!out || max_out <= 0)
    return cst_llm_list_models_meta(api_base, api_key, NULL, 0, err, err_sz);
  cst_model_meta_t *m = calloc((size_t)max_out, sizeof(*m));
  if (!m) {
    if (err && err_sz)
      snprintf(err, err_sz, "out of memory");
    return -1;
  }
  int n = cst_llm_list_models_meta(api_base, api_key, m, max_out, err, err_sz);
  for (int i = 0; i < n; i++)
    snprintf(out[i], 128, "%s", m[i].id);
  free(m);
  return n;
}

/* 0 on completed HTTP exchange (status in *http_out), -1 on transport error. */
static int models_http_get(const char *url, const char *api_key,
                           const char *user_agent, cst_buf_t *body,
                           long *http_out, char *err, size_t err_sz) {
  CURL *curl = curl_easy_init();
  if (!curl) {
    snprintf(err, err_sz, "curl init failed");
    return -1;
  }
  cst_curl_apply_ca(curl);
  struct curl_slist *hdrs = curl_slist_append(NULL, "Accept: application/json");
  char auth[1024];
  if (api_key && api_key[0]) {
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", api_key);
    hdrs = curl_slist_append(hdrs, auth);
  }
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, models_write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, body);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  if (user_agent && user_agent[0])
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent);
  CURLcode rc = curl_easy_perform(curl);
  long http = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
  curl_slist_free_all(hdrs);
  curl_easy_cleanup(curl);
  memset(auth, 0, sizeof(auth));
  *http_out = http;
  if (rc != CURLE_OK) {
    snprintf(err, err_sz, "curl: %s", curl_easy_strerror(rc));
    return -1;
  }
  return 0;
}

/* WorkBuddy's gateway has no GET /v2/models (404); its live model list is the
 * cloud product config GET {origin}/v3/config. The server only returns the
 * coding model catalog (`agents: ["cli"]`) when the UA carries `CLI/`. */
static int workbuddy_base_origin(const char *api_base, char *origin,
                                 size_t origin_sz, int *is_wb_host) {
  *is_wb_host = 0;
  origin[0] = 0;
  if (!api_base || !api_base[0])
    return 0;
  const char *scheme = strstr(api_base, "://");
  if (!scheme)
    return 0;
  const char *host = scheme + 3;
  const char *slash = strchr(host, '/');
  const char *host_end = slash ? slash : api_base + strlen(api_base);
  size_t hlen = (size_t)(host_end - host);
  if ((hlen == 12 && strncmp(host, "workbuddy.cn", 12) == 0) ||
      (hlen > 12 && strncmp(host_end - 13, ".workbuddy.cn", 13) == 0))
    *is_wb_host = 1;
  /* A custom proxy may keep WorkBuddy's /v2 path on another host. */
  if (!*is_wb_host && (!slash || strcmp(slash, "/v2") != 0))
    return 0;
  size_t olen = (size_t)(host_end - api_base);
  if (olen == 0 || olen >= origin_sz)
    return 0;
  memcpy(origin, api_base, olen);
  origin[olen] = 0;
  return 1;
}

static const cJSON *wb_find_model(const cJSON *models, const char *id) {
  if (!cJSON_IsArray(models) || !id)
    return NULL;
  const cJSON *it;
  cJSON_ArrayForEach(it, models) {
    const cJSON *mid = cJSON_GetObjectItemCaseSensitive(it, "id");
    if (cJSON_IsString(mid) && strcmp(mid->valuestring, id) == 0)
      return it;
  }
  return NULL;
}

static int wb_media_tag(const cJSON *it) {
  const cJSON *tags = cJSON_GetObjectItemCaseSensitive(it, "tags");
  if (!cJSON_IsArray(tags))
    return 0;
  const cJSON *t;
  cJSON_ArrayForEach(t, tags) {
    if (cJSON_IsString(t) && t->valuestring &&
        (strstr(t->valuestring, "image") || strstr(t->valuestring, "video") ||
         strstr(t->valuestring, "completion")))
      return 1;
  }
  return 0;
}

static int wb_add_model(cst_model_meta_t *out, int n, int max_out,
                        const char *id, const cJSON *it) {
  if (!id || !id[0] || n >= max_out || strlen(id) >= sizeof(out->id))
    return n;
  if (!model_id_is_chat(id))
    return n;
  for (int i = 0; i < n; i++)
    if (strcmp(out[i].id, id) == 0)
      return n;
  memset(&out[n], 0, sizeof(out[n]));
  out[n].vision = -1;
  snprintf(out[n].id, sizeof(out[n].id), "%s", id);
  if (cJSON_IsObject(it)) {
    const cJSON *ctx = cJSON_GetObjectItemCaseSensitive(it, "maxInputTokens");
    if (!cJSON_IsNumber(ctx) || ctx->valuedouble <= 0)
      ctx = cJSON_GetObjectItemCaseSensitive(it, "contextWindow");
    if (cJSON_IsNumber(ctx) && ctx->valuedouble > 0)
      out[n].context = (long)ctx->valuedouble;
    const cJSON *vis = cJSON_GetObjectItemCaseSensitive(it, "supportsImages");
    if (cJSON_IsBool(vis))
      out[n].vision = cJSON_IsTrue(vis) ? 1 : 0;
  }
  return n + 1;
}

/* Prefer the curated `cli` agent model order; fall back to chat-tool models
 * in data.models when that agent entry is absent. */
static int parse_workbuddy_config(const char *json, cst_model_meta_t *out,
                                  int max_out) {
  cJSON *root = cJSON_Parse(json ? json : "");
  if (!root)
    return -1;
  const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
  const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
  int n = -1;
  if (cJSON_IsObject(data) &&
      (!cJSON_IsNumber(code) || code->valuedouble == 0)) {
    const cJSON *models = cJSON_GetObjectItemCaseSensitive(data, "models");
    const cJSON *agents = cJSON_GetObjectItemCaseSensitive(data, "agents");
    n = 0;
    const cJSON *ag;
    cJSON_ArrayForEach(ag, agents) {
      const cJSON *name = cJSON_GetObjectItemCaseSensitive(ag, "name");
      if (!cJSON_IsString(name) || strcmp(name->valuestring, "cli") != 0)
        continue;
      const cJSON *ids = cJSON_GetObjectItemCaseSensitive(ag, "models");
      const cJSON *id;
      cJSON_ArrayForEach(id, ids) {
        if (!cJSON_IsString(id) || !id->valuestring)
          continue;
        n = wb_add_model(out, n, max_out, id->valuestring,
                         wb_find_model(models, id->valuestring));
      }
      break;
    }
    if (n == 0 && cJSON_IsArray(models)) {
      const cJSON *it;
      cJSON_ArrayForEach(it, models) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (!cJSON_IsString(id) || !id->valuestring)
          continue;
        if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(it,
                                                         "supportsToolCall")) ||
            wb_media_tag(it) || strncmp(id->valuestring, "codewise-", 9) == 0 ||
            strncmp(id->valuestring, "completion", 10) == 0)
          continue;
        n = wb_add_model(out, n, max_out, id->valuestring, it);
      }
    }
    if (n <= 0)
      n = -1;
  }
  cJSON_Delete(root);
  return n;
}

int cst_llm_list_models_meta(const char *api_base, const char *api_key,
                             cst_model_meta_t *out, int max_out, char *err,
                             size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!api_base || !api_base[0] || !out || max_out <= 0) {
    snprintf(err, err_sz, "bad request");
    return -1;
  }
  char origin[600], cfg_url[700], err_keep[256] = "";
  int is_wb_host = 0;
  if (workbuddy_base_origin(api_base, origin, sizeof(origin), &is_wb_host)) {
    snprintf(cfg_url, sizeof(cfg_url), "%s/v3/config", origin);
    cst_buf_t body = {0};
    long http = 0;
    int grc = models_http_get(cfg_url, api_key,
                              "WorkBuddy/5.11.8 CLI/2.176.0", &body, &http,
                              err, err_sz);
    int n = -1;
    if (grc == 0) {
      if (http == 401 || http == 403) {
        snprintf(err, err_sz, "HTTP %ld: the API key was rejected", http);
        cst_buf_free(&body);
        return CST_MODELS_AUTH;
      }
      if (http < 400) {
        n = parse_workbuddy_config(body.buf ? body.buf : "", out, max_out);
        if (n <= 0)
          snprintf(err, err_sz, "unexpected /v3/config response");
      } else {
        snprintf(err, err_sz, "HTTP %ld from %s", http, cfg_url);
      }
    }
    cst_buf_free(&body);
    if (n > 0)
      return n;
    /* WorkBuddy itself has no /models route; report the /v3/config failure so
     * callers fall back to their built-in model list. A custom /v2 proxy may
     * still implement /models, so try that below. */
    if (is_wb_host)
      return n;
    snprintf(err_keep, sizeof(err_keep), "%s", err);
  }

  CURL *curl = curl_easy_init();
  if (!curl) {
    snprintf(err, err_sz, "curl init failed");
    return -1;
  }
  char url[1024];
  size_t bl = strlen(api_base);
  while (bl && api_base[bl - 1] == '/')
    bl--;
  snprintf(url, sizeof(url), "%.*s/models", (int)bl, api_base);
  struct curl_slist *hdrs = curl_slist_append(NULL, "Accept: application/json");
  char auth[700];
  if (api_key && api_key[0]) {
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", api_key);
    hdrs = curl_slist_append(hdrs, auth);
  }
  cst_buf_t body = {0};
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, models_write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  CURLcode rc = curl_easy_perform(curl);
  long http = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
  curl_slist_free_all(hdrs);
  curl_easy_cleanup(curl);
  memset(auth, 0, sizeof(auth));

  int n = -1;
  if (rc != CURLE_OK) {
    snprintf(err, err_sz, "curl: %s", curl_easy_strerror(rc));
  } else if (http == 401 || http == 403) {
    snprintf(err, err_sz, "HTTP %ld: the API key was rejected", http);
    n = CST_MODELS_AUTH;
  } else if (http >= 400) {
    if (err_keep[0])
      snprintf(err, err_sz, "%s", err_keep);
    else
      snprintf(err, err_sz, "HTTP %ld from %s", http, url);
  } else {
    n = parse_models(body.buf ? body.buf : "", out, max_out);
    if (n < 0)
      snprintf(err, err_sz, "unexpected /models response");
  }
  cst_buf_free(&body);
  return n;
}
