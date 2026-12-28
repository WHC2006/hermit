/* Gemini Generative Language API (api_style = gemini-native).
 *
 * Wire: POST {base}/v1beta/models/{model}:streamGenerateContent?alt=sse
 * with x-goog-api-key (or Authorization: Bearer). History stays in Hermit's
 * OpenAI-shaped tool_calls_json; this file converts to functionCall /
 * functionResponse parts on the way out and back. agent_loop callbacks
 * (on_delta / on_native_tool) are unchanged.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_attach.h"
#include "cst_hermit_glyph.h"
#include "cst_llm_retry.h"
#include "cst_tools.h"
#include "cst_util.h"
#include "llm_internal.h"
#include "os_compat.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#define strncasecmp _strnicmp
#else
#include <strings.h>
#include <unistd.h>
#endif

#define ERRBODY_MAX 4096
#define LLM_MAX_RETRIES 3

/* --- request body -------------------------------------------------------- */

static size_t wire_tool_cap(const cst_llm_request_t *req) {
  size_t cap =
      req->tool_out_cap ? req->tool_out_cap : (size_t)CST_DEFAULT_TOOL_OUT_CAP;
  return cap;
}

static char *truncate_middle(const char *s, size_t cap, int *out_trunc) {
  return cst_utf8_cap_middle(s ? s : "", cap, NULL, out_trunc);
}

/* Normalize api_base → …/v1beta (strip trailing /openai if present). */
static void gemini_base(const char *base, char *out, size_t n) {
  size_t l = base ? strlen(base) : 0;
  while (l && base[l - 1] == '/')
    l--;
  if (l >= 7 && strncmp(base + l - 7, "/openai", 7) == 0)
    l -= 7;
  if (l >= 7 && strncmp(base + l - 7, "/v1beta", 7) == 0)
    snprintf(out, n, "%.*s", (int)l, base);
  else if (l >= 3 && strncmp(base + l - 3, "/v1", 3) == 0)
    snprintf(out, n, "%.*sbeta", (int)l, base); /* /v1 → /v1beta */
  else
    snprintf(out, n, "%.*s/v1beta", (int)l, base ? base : "");
}

static void stream_url(const char *base, const char *model, char *out,
                       size_t n) {
  char root[768];
  gemini_base(base, root, sizeof(root));
  const char *m = model ? model : "";
  if (strncmp(m, "models/", 7) == 0)
    m += 7;
  snprintf(out, n, "%s/models/%s:streamGenerateContent?alt=sse", root, m);
}

static cJSON *openai_tools_to_gemini(cJSON *openai) {
  cJSON *decls = cJSON_CreateArray();
  cJSON *wrap = cJSON_CreateArray();
  if (!cJSON_IsArray(openai)) {
    cJSON_Delete(decls);
    return wrap;
  }
  const cJSON *t;
  cJSON_ArrayForEach(t, openai) {
    const cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function");
    if (!cJSON_IsObject(fn))
      fn = t;
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(fn, "name");
    if (!cJSON_IsString(name) || !name->valuestring[0])
      continue;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", name->valuestring);
    const cJSON *desc = cJSON_GetObjectItemCaseSensitive(fn, "description");
    if (cJSON_IsString(desc))
      cJSON_AddStringToObject(o, "description", desc->valuestring);
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(fn, "parameters");
    if (cJSON_IsObject(params))
      cJSON_AddItemToObject(o, "parameters", cJSON_Duplicate(params, 1));
    else {
      cJSON *schema = cJSON_AddObjectToObject(o, "parameters");
      cJSON_AddStringToObject(schema, "type", "object");
      cJSON_AddObjectToObject(schema, "properties");
    }
    cJSON_AddItemToArray(decls, o);
  }
  if (cJSON_GetArraySize(decls) > 0) {
    cJSON *tool = cJSON_CreateObject();
    cJSON_AddItemToObject(tool, "functionDeclarations", decls);
    cJSON_AddItemToArray(wrap, tool);
  } else {
    cJSON_Delete(decls);
  }
  return wrap;
}

static const char *thought_sig_from_extra(const cJSON *extra) {
  if (!cJSON_IsObject(extra))
    return NULL;
  const cJSON *ts = cJSON_GetObjectItemCaseSensitive(extra, "thoughtSignature");
  if (cJSON_IsString(ts) && ts->valuestring[0])
    return ts->valuestring;
  const cJSON *google = cJSON_GetObjectItemCaseSensitive(extra, "google");
  const cJSON *sig =
      cJSON_GetObjectItemCaseSensitive(google, "thought_signature");
  if (cJSON_IsString(sig) && sig->valuestring[0])
    return sig->valuestring;
  return NULL;
}

static cJSON *function_call_part(const cJSON *tc) {
  const cJSON *id = cJSON_GetObjectItemCaseSensitive(tc, "id");
  const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
  const cJSON *name = cJSON_GetObjectItemCaseSensitive(fn, "name");
  const cJSON *args = cJSON_GetObjectItemCaseSensitive(fn, "arguments");
  if (!cJSON_IsString(name))
    return NULL;
  cJSON *part = cJSON_CreateObject();
  cJSON *fc = cJSON_AddObjectToObject(part, "functionCall");
  cJSON_AddStringToObject(fc, "name", name->valuestring);
  if (cJSON_IsString(id) && id->valuestring[0])
    cJSON_AddStringToObject(fc, "id", id->valuestring);
  cJSON *input = NULL;
  if (cJSON_IsString(args) && args->valuestring[0])
    input = cJSON_Parse(args->valuestring);
  if (!cJSON_IsObject(input)) {
    cJSON_Delete(input);
    input = cJSON_CreateObject();
  }
  cJSON_AddItemToObject(fc, "args", input);
  const cJSON *extra = cJSON_GetObjectItemCaseSensitive(tc, "extra_content");
  const char *sig = thought_sig_from_extra(extra);
  if (sig)
    cJSON_AddStringToObject(part, "thoughtSignature", sig);
  return part;
}

static cJSON *function_response_part(const char *id, const char *name,
                                     const char *content, size_t cap) {
  cJSON *part = cJSON_CreateObject();
  cJSON *fr = cJSON_AddObjectToObject(part, "functionResponse");
  cJSON_AddStringToObject(fr, "name", (name && name[0]) ? name : "tool");
  if (id && id[0])
    cJSON_AddStringToObject(fr, "id", id);
  int truncated = 0;
  char *cut = truncate_middle(content ? content : "", cap, &truncated);
  cJSON *resp = cJSON_AddObjectToObject(fr, "response");
  /* A capped payload is a string with a marker, never a JSON object/array. */
  cJSON *parsed =
      (!truncated && cut && cut[0]) ? cJSON_Parse(cut) : NULL;
  if (cJSON_IsObject(parsed) || cJSON_IsArray(parsed)) {
    cJSON_AddItemToObject(resp, "result", parsed);
  } else {
    cJSON_Delete(parsed);
    cJSON_AddStringToObject(resp, "result", cut ? cut : "");
  }
  free(cut);
  return part;
}

static char *image_notes(const cst_llm_request_t *req, const cst_message_t *m,
                         const char *why) {
  cst_buf_t b = {0};
  cst_buf_printf(&b, "[image omitted: %s]", why ? why : "unsupported");
  for (int i = 0; m && i < m->nattach; i++) {
    if (m->attach[i].for_user || !cst_attach_is_image(&m->attach[i]))
      continue;
    char path_note[OS_PATH_MAX + 256];
    cst_attach_path_note(req->session_path, &m->attach[i], path_note,
                         sizeof(path_note));
    cst_buf_printf(&b, "\n%s", path_note);
  }
  if (m && m->content && m->content[0]) {
    cst_buf_puts(&b, "\n");
    cst_buf_puts(&b, m->content);
  }
  return cst_buf_steal(&b);
}

static cJSON *image_part(const cst_llm_request_t *req, const cst_attachment_t *a,
                         size_t *budget, char *why, size_t why_sz) {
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
    snprintf(why, why_sz, "image budget exhausted");
    free(data);
    return NULL;
  }
  *budget -= n;
  char mime[32];
  cst_attach_sniff(data, n, mime, sizeof(mime));
  char *b64 = cst_base64_encode(data, n);
  free(data);
  if (!b64) {
    snprintf(why, why_sz, "out of memory");
    return NULL;
  }
  cJSON *p = cJSON_CreateObject();
  cJSON *blob = cJSON_AddObjectToObject(p, "inlineData");
  cJSON_AddStringToObject(blob, "mimeType", mime[0] ? mime : "image/png");
  cJSON_AddStringToObject(blob, "data", b64);
  free(b64);
  return p;
}

static char *document_text(const cst_llm_request_t *req,
                           const cst_attachment_t *a, size_t *budget, char *why,
                           size_t why_sz) {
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

static void add_text_part(cJSON *parts, const char *text) {
  if (!text || !text[0])
    return;
  char *san = cst_utf8_sanitize(text, strlen(text), NULL);
  cJSON *p = cJSON_CreateObject();
  cJSON_AddStringToObject(p, "text", san ? san : "");
  free(san);
  cJSON_AddItemToArray(parts, p);
}

static void add_attachments(const cst_llm_request_t *req, cJSON *parts,
                            const cst_message_t *m, size_t *img_budget,
                            size_t *doc_budget, const char *img_off) {
  if (!m->attach)
    return;
  for (int k = 0; k < m->nattach; k++) {
    const cst_attachment_t *a = &m->attach[k];
    if (a->for_user)
      continue; /* belongs to the person, not to the model */
    char why[256]; /* match err[] in image_part/document_text (-Wformat-truncation) */
    char path_note[OS_PATH_MAX + 256];
    cst_attach_path_note(req->session_path, a, path_note, sizeof(path_note));
    if (cst_attach_is_image(a)) {
      if (img_off) {
        cst_buf_t b = {0};
        cst_buf_printf(&b, "%s [image \"%s\" omitted: %s]", path_note,
                       a->name, img_off);
        add_text_part(parts, b.buf);
        cst_buf_free(&b);
        continue;
      }
      cJSON *p = image_part(req, a, img_budget, why, sizeof(why));
      if (p) {
        cJSON_AddItemToArray(parts, p);
        add_text_part(parts, path_note);
      } else {
        cst_buf_t b = {0};
        cst_buf_printf(&b, "%s [image \"%s\" omitted: %s]", path_note,
                       a->name, why);
        add_text_part(parts, b.buf);
        cst_buf_free(&b);
      }
    } else {
      char *doc = document_text(req, a, doc_budget, why, sizeof(why));
      if (doc) {
        add_text_part(parts, doc);
        free(doc);
      } else {
        cst_buf_t b = {0};
        cst_buf_printf(&b, "%s [document \"%s\" omitted: %s]", path_note,
                       a->name, why);
        add_text_part(parts, b.buf);
        cst_buf_free(&b);
      }
    }
  }
}

static cJSON *user_parts(const cst_llm_request_t *req, const cst_message_t *m,
                         size_t *img_budget, size_t *doc_budget,
                         const char *img_off) {
  cJSON *parts = cJSON_CreateArray();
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
  const char *text = m->content ? m->content : "";
  if (has_img && img_off && !has_doc) {
    noted = image_notes(req, m, img_off);
    text = noted ? noted : text;
    has_img = 0;
  }
  add_text_part(parts, text);
  if (has_img || has_doc)
    add_attachments(req, parts, m, img_budget, doc_budget, img_off);
  free(noted);
  if (cJSON_GetArraySize(parts) == 0)
    add_text_part(parts, "");
  return parts;
}

static cJSON *model_parts(const cst_message_t *m) {
  cJSON *parts = cJSON_CreateArray();
  if (m->content && m->content[0])
    add_text_part(parts, m->content);
  if (m->tool_calls_json && m->tool_calls_json[0]) {
    cJSON *tc = cJSON_Parse(m->tool_calls_json);
    if (cJSON_IsArray(tc)) {
      const cJSON *it;
      cJSON_ArrayForEach(it, tc) {
        cJSON *block = function_call_part(it);
        if (block)
          cJSON_AddItemToArray(parts, block);
      }
    }
    cJSON_Delete(tc);
  }
  if (cJSON_GetArraySize(parts) == 0)
    add_text_part(parts, "");
  return parts;
}

/* strdup'd tool name for call id, or NULL. Caller frees. */
static char *tool_name_for_id(const cst_llm_request_t *req, const char *id) {
  if (!req || !id || !id[0])
    return NULL;
  for (int i = 0; i < req->nmsgs; i++) {
    const cst_message_t *m = &req->msgs[i];
    if (m->role != CST_ROLE_ASSISTANT || !m->tool_calls_json)
      continue;
    cJSON *tc = cJSON_Parse(m->tool_calls_json);
    if (!cJSON_IsArray(tc)) {
      cJSON_Delete(tc);
      continue;
    }
    const cJSON *it;
    cJSON_ArrayForEach(it, tc) {
      const cJSON *cid = cJSON_GetObjectItemCaseSensitive(it, "id");
      if (!cJSON_IsString(cid) || strcmp(cid->valuestring, id) != 0)
        continue;
      const cJSON *fn = cJSON_GetObjectItemCaseSensitive(it, "function");
      const cJSON *name = cJSON_GetObjectItemCaseSensitive(fn, "name");
      char *dup =
          cJSON_IsString(name) && name->valuestring ? strdup(name->valuestring)
                                                    : NULL;
      cJSON_Delete(tc);
      return dup;
    }
    cJSON_Delete(tc);
  }
  return NULL;
}

static void add_thinking_config(cJSON *gen, const char *effort) {
  if (!effort || !effort[0] || strcmp(effort, "none") == 0)
    return;
  const char *level = "MEDIUM";
  if (strcmp(effort, "low") == 0)
    level = "LOW";
  else if (strcmp(effort, "medium") == 0)
    level = "MEDIUM";
  else if (strcmp(effort, "high") == 0 || strcmp(effort, "max") == 0 ||
           strcmp(effort, "xhigh") == 0)
    level = "HIGH";
  cJSON *tc = cJSON_AddObjectToObject(gen, "thinkingConfig");
  cJSON_AddStringToObject(tc, "thinkingLevel", level);
}

char *cst_llm_gemini_build_body(const cst_llm_request_t *req) {
  if (!req || !req->model)
    return NULL;
  cJSON *root = cJSON_CreateObject();
  cJSON *contents = cJSON_AddArrayToObject(root, "contents");
  cst_buf_t sys = {0};
  size_t tcap = wire_tool_cap(req);
  size_t img_budget = CST_ATTACH_MAX_TOTAL;
  size_t doc_budget = CST_ATTACH_MAX_TOTAL;
  const char *img_off =
      req->images_off ? "this model does not take images" : NULL;
  cJSON *pending_user = NULL;

  for (int i = 0; i < req->nmsgs; i++) {
    const cst_message_t *m = &req->msgs[i];
    cst_role_t role = m->role;
    if (role == CST_ROLE_TOOL && !m->tool_call_id[0])
      role = CST_ROLE_USER;

    if (role == CST_ROLE_SYSTEM) {
      if (sys.len)
        cst_buf_puts(&sys, "\n\n");
      cst_buf_puts(&sys, m->content ? m->content : "");
      continue;
    }

    if (role == CST_ROLE_TOOL) {
      if (!pending_user) {
        pending_user = cJSON_CreateObject();
        cJSON_AddStringToObject(pending_user, "role", "user");
        cJSON_AddArrayToObject(pending_user, "parts");
      }
      cJSON *parts = cJSON_GetObjectItemCaseSensitive(pending_user, "parts");
      char *name = tool_name_for_id(req, m->tool_call_id);
      cJSON *fr =
          function_response_part(m->tool_call_id, name, m->content, tcap);
      free(name);
      cJSON_AddItemToArray(parts, fr);
      continue;
    }

    if (role == CST_ROLE_USER) {
      if (!pending_user) {
        pending_user = cJSON_CreateObject();
        cJSON_AddStringToObject(pending_user, "role", "user");
        cJSON_AddItemToObject(
            pending_user, "parts",
            user_parts(req, m, &img_budget, &doc_budget, img_off));
      } else {
        cJSON *parts = cJSON_GetObjectItemCaseSensitive(pending_user, "parts");
        cJSON *more = user_parts(req, m, &img_budget, &doc_budget, img_off);
        cJSON *it;
        while ((it = cJSON_DetachItemFromArray(more, 0)) != NULL)
          cJSON_AddItemToArray(parts, it);
        cJSON_Delete(more);
      }
      continue;
    }

    if (pending_user) {
      cJSON_AddItemToArray(contents, pending_user);
      pending_user = NULL;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "role", "model");
    cJSON_AddItemToObject(o, "parts", model_parts(m));
    cJSON_AddItemToArray(contents, o);
  }
  if (pending_user)
    cJSON_AddItemToArray(contents, pending_user);

  if (sys.len) {
    cJSON *si = cJSON_AddObjectToObject(root, "systemInstruction");
    cJSON *parts = cJSON_AddArrayToObject(si, "parts");
    add_text_part(parts, sys.buf ? sys.buf : "");
  }
  cst_buf_free(&sys);

  if (req->enable_tools) {
    cJSON *tools = req->tools_json ? cJSON_Parse(req->tools_json)
                                   : cst_tools_schema_cfg(req->tool_cfg);
    cJSON *converted = openai_tools_to_gemini(tools);
    cJSON_Delete(tools);
    if (cJSON_GetArraySize(converted) > 0) {
      cJSON_AddItemToObject(root, "tools", converted);
      cJSON *tcfg = cJSON_AddObjectToObject(root, "toolConfig");
      cJSON *fcc = cJSON_AddObjectToObject(tcfg, "functionCallingConfig");
      cJSON_AddStringToObject(fcc, "mode",
                              req->tool_choice_none ? "NONE" : "AUTO");
    } else {
      cJSON_Delete(converted);
    }
  }

  int need_gen = 0;
  cJSON *gen = cJSON_CreateObject();
  if (req->max_tokens > 0) {
    cJSON_AddNumberToObject(gen, "maxOutputTokens", req->max_tokens);
    need_gen = 1;
  }
  if (req->temperature > 0) {
    cJSON_AddNumberToObject(gen, "temperature", req->temperature);
    need_gen = 1;
  }
  if (req->top_p > 0) {
    cJSON_AddNumberToObject(gen, "topP", req->top_p);
    need_gen = 1;
  }
  if (req->reasoning_effort) {
    add_thinking_config(gen, req->reasoning_effort);
    if (cJSON_GetObjectItemCaseSensitive(gen, "thinkingConfig"))
      need_gen = 1;
  }
  if (need_gen)
    cJSON_AddItemToObject(root, "generationConfig", gen);
  else
    cJSON_Delete(gen);

  char *out = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return out;
}

/* --- streaming ----------------------------------------------------------- */

typedef struct {
  char id[96];
  char name[96];
  char *args_json;
  char *extra_json;
  int open_fired;
  int emitted;
} call_t;

typedef struct {
  const cst_llm_request_t *req;
  cst_llm_stats_t *st;
  CURL *curl;
  cst_buf_t line;
  cst_buf_t errbody;
  call_t *calls;
  int ncalls;
  int cap;
  int in_think;
  int done;
  int stopped;
  int emitted_any;
  int http_checked;
  int error_body;
  long retry_after_ms;
  int has_retry_after;
  long last_tokens;
  double t0;
  FILE *rec;
  int synth_id;
} gem_sse_t;

static int flag_set(volatile int *f) { return f && *f; }

static void emit_text(gem_sse_t *s, const char *t, size_t n) {
  if (!t || !n)
    return;
  s->emitted_any = 1;
  if (s->req->on_delta)
    s->req->on_delta(t, n, s->req->userdata);
}

static call_t *call_push(gem_sse_t *s) {
  if (s->ncalls >= s->cap) {
    int ncap = s->cap ? s->cap * 2 : 4;
    call_t *nb = realloc(s->calls, (size_t)ncap * sizeof(*nb));
    if (!nb)
      return NULL;
    for (int i = s->cap; i < ncap; i++)
      memset(&nb[i], 0, sizeof(nb[i]));
    s->calls = nb;
    s->cap = ncap;
  }
  call_t *c = &s->calls[s->ncalls++];
  memset(c, 0, sizeof(*c));
  return c;
}

static void call_emit(gem_sse_t *s, call_t *c) {
  if (!c || c->emitted || !c->name[0])
    return;
  if (!s->req->on_native_tool)
    return;
  const char *args = c->args_json ? c->args_json : "{}";
  cJSON *j = cJSON_Parse(args);
  int valid = cJSON_IsObject(j) || cJSON_IsArray(j);
  cJSON_Delete(j);
  s->req->on_native_tool(c->id, c->name, valid ? args : NULL,
                         c->extra_json ? c->extra_json : "", s->req->userdata);
  c->emitted = 1;
  s->emitted_any = 1;
}

static void calls_emit_all(gem_sse_t *s) {
  for (int i = 0; i < s->ncalls; i++)
    call_emit(s, &s->calls[i]);
}

static void apply_usage(gem_sse_t *s, const cJSON *usage) {
  if (!cJSON_IsObject(usage) || !s->st)
    return;
  const cJSON *prompt =
      cJSON_GetObjectItemCaseSensitive(usage, "promptTokenCount");
  const cJSON *cand =
      cJSON_GetObjectItemCaseSensitive(usage, "candidatesTokenCount");
  const cJSON *cached =
      cJSON_GetObjectItemCaseSensitive(usage, "cachedContentTokenCount");
  if (cJSON_IsNumber(prompt))
    s->st->prompt_tokens = (long)prompt->valuedouble;
  if (cJSON_IsNumber(cand))
    s->st->completion_tokens = (long)cand->valuedouble;
  if (cJSON_IsNumber(cached)) {
    s->st->cache_reported = 1;
    s->st->cached_tokens = (long)cached->valuedouble;
  }
  long miss = s->st->prompt_tokens - s->st->cached_tokens;
  s->st->cache_miss_tokens = miss > 0 ? miss : 0;
  s->last_tokens = s->st->prompt_tokens + s->st->completion_tokens;
  if (s->last_tokens <= 0)
    s->last_tokens = s->st->prompt_tokens;
}

static void map_finish_reason(gem_sse_t *s, const char *reason) {
  if (!s->st || !reason || !reason[0])
    return;
  if (strcmp(reason, "STOP") == 0) {
    /* STOP with tools still maps to tool_calls if we emitted any. */
    int any_tool = 0;
    for (int i = 0; i < s->ncalls; i++)
      if (s->calls[i].name[0])
        any_tool = 1;
    snprintf(s->st->finish_reason, sizeof(s->st->finish_reason), "%s",
             any_tool ? "tool_calls" : "stop");
  } else if (strcmp(reason, "MAX_TOKENS") == 0)
    snprintf(s->st->finish_reason, sizeof(s->st->finish_reason), "length");
  else if (strcmp(reason, "MALFORMED_FUNCTION_CALL") == 0 ||
           strstr(reason, "FUNCTION") != NULL)
    snprintf(s->st->finish_reason, sizeof(s->st->finish_reason), "tool_calls");
  else
    snprintf(s->st->finish_reason, sizeof(s->st->finish_reason), "%s", reason);
}

static void handle_part(gem_sse_t *s, const cJSON *part) {
  if (!cJSON_IsObject(part))
    return;
  const cJSON *thought = cJSON_GetObjectItemCaseSensitive(part, "thought");
  int is_thought = cJSON_IsTrue(thought);
  const cJSON *text = cJSON_GetObjectItemCaseSensitive(part, "text");
  if (cJSON_IsString(text) && text->valuestring[0]) {
    if (is_thought) {
      if (!s->in_think) {
        emit_text(s, "<think>", 7);
        s->in_think = 1;
      }
      emit_text(s, text->valuestring, strlen(text->valuestring));
    } else {
      if (s->in_think) {
        emit_text(s, "</think>", 8);
        s->in_think = 0;
      }
      emit_text(s, text->valuestring, strlen(text->valuestring));
    }
  }

  const cJSON *fc = cJSON_GetObjectItemCaseSensitive(part, "functionCall");
  if (cJSON_IsObject(fc)) {
    if (s->in_think) {
      emit_text(s, "</think>", 8);
      s->in_think = 0;
    }
    call_t *c = call_push(s);
    if (!c)
      return;
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(fc, "name");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(fc, "id");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(fc, "args");
    if (cJSON_IsString(name))
      snprintf(c->name, sizeof(c->name), "%s", name->valuestring);
    if (cJSON_IsString(id) && id->valuestring[0])
      snprintf(c->id, sizeof(c->id), "%s", id->valuestring);
    else {
      s->synth_id++;
      snprintf(c->id, sizeof(c->id), "call_%d", s->synth_id);
    }
    if (cJSON_IsObject(args) || cJSON_IsArray(args)) {
      char *aj = cJSON_PrintUnformatted(args);
      c->args_json = aj;
    } else {
      c->args_json = strdup("{}");
    }
    const cJSON *sig =
        cJSON_GetObjectItemCaseSensitive(part, "thoughtSignature");
    if (cJSON_IsString(sig) && sig->valuestring[0]) {
      cJSON *ex = cJSON_CreateObject();
      cJSON *google = cJSON_AddObjectToObject(ex, "google");
      cJSON_AddStringToObject(google, "thought_signature", sig->valuestring);
      c->extra_json = cJSON_PrintUnformatted(ex);
      cJSON_Delete(ex);
    }
    if (!c->open_fired && s->req->on_native_open) {
      s->req->on_native_open(s->ncalls - 1, c->id, c->name, s->req->userdata);
      c->open_fired = 1;
    }
    call_emit(s, c);
  }
}

static void handle_payload(gem_sse_t *s, const char *payload) {
  if (!payload || !payload[0] || strcmp(payload, "[DONE]") == 0)
    return;
  cJSON *root = cJSON_Parse(payload);
  if (!root)
    return;

  const cJSON *err = cJSON_GetObjectItemCaseSensitive(root, "error");
  if (cJSON_IsObject(err)) {
    const cJSON *msg = cJSON_GetObjectItemCaseSensitive(err, "message");
    if (cJSON_IsString(msg) && s->st)
      snprintf(s->st->error, sizeof(s->st->error), "%s", msg->valuestring);
    cJSON_Delete(root);
    return;
  }

  apply_usage(s, cJSON_GetObjectItemCaseSensitive(root, "usageMetadata"));

  const cJSON *cands = cJSON_GetObjectItemCaseSensitive(root, "candidates");
  if (cJSON_IsArray(cands)) {
    const cJSON *cand = cJSON_GetArrayItem(cands, 0);
    if (cJSON_IsObject(cand)) {
      const cJSON *content = cJSON_GetObjectItemCaseSensitive(cand, "content");
      const cJSON *parts = cJSON_GetObjectItemCaseSensitive(content, "parts");
      if (cJSON_IsArray(parts)) {
        const cJSON *part;
        cJSON_ArrayForEach(part, parts)
          handle_part(s, part);
      }
      const cJSON *fr = cJSON_GetObjectItemCaseSensitive(cand, "finishReason");
      if (cJSON_IsString(fr) && fr->valuestring[0]) {
        map_finish_reason(s, fr->valuestring);
        s->done = 1;
        if (s->in_think) {
          emit_text(s, "</think>", 8);
          s->in_think = 0;
        }
        calls_emit_all(s);
      }
    }
  }

  cJSON_Delete(root);
}

static int sse_feed(gem_sse_t *s, const char *data, size_t n) {
  if (s->st && s->st->t_first_byte_ms < 0)
    s->st->t_first_byte_ms = os_now_ms() - s->t0;
  if (s->rec)
    fwrite(data, 1, n, s->rec);
  if (s->error_body) {
    if (s->errbody.len < ERRBODY_MAX)
      cst_buf_append(&s->errbody, data,
                     n < ERRBODY_MAX - s->errbody.len
                         ? n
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
  gem_sse_t *s = userdata;
  size_t n = size * nmemb;
  if (!s->http_checked) {
    long code = 0;
    curl_easy_getinfo(s->curl, CURLINFO_RESPONSE_CODE, &code);
    s->http_checked = 1;
    if (code >= 400)
      s->error_body = 1;
  }
  if (sse_feed(s, ptr, n) != 0)
    return 0;
  return n;
}

static size_t header_cb(char *buf, size_t size, size_t nmemb, void *ud) {
  gem_sse_t *s = ud;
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

static int xferinfo_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                       curl_off_t ultotal, curl_off_t ulnow) {
  (void)dltotal;
  (void)dlnow;
  (void)ultotal;
  (void)ulnow;
  gem_sse_t *s = clientp;
  return (flag_set(s->req->cancel_flag) || flag_set(s->req->stop_flag)) ? 1 : 0;
}

static void sse_reset(gem_sse_t *s) {
  for (int i = 0; i < s->ncalls; i++) {
    free(s->calls[i].args_json);
    free(s->calls[i].extra_json);
  }
  free(s->calls);
  s->calls = NULL;
  s->ncalls = s->cap = 0;
  cst_buf_free(&s->line);
  cst_buf_free(&s->errbody);
  s->in_think = 0;
  s->done = 0;
  s->stopped = 0;
  s->http_checked = 0;
  s->error_body = 0;
  s->retry_after_ms = 0;
  s->has_retry_after = 0;
  s->last_tokens = 0;
  s->synth_id = 0;
}

static void trace_path(const char *dir, int seq, const char *ext, char *out,
                       size_t n) {
  snprintf(out, n, "%s/%04d.%s", dir, seq, ext);
}

static void format_http_error(gem_sse_t *s, long http, char *err,
                              size_t err_sz) {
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

static int replay_run(gem_sse_t *s, const char *dir, int seq, char *err,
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

static void rate_limit_sleep(long ms, const cst_llm_request_t *req,
                             const char *reason) {
  if (req->on_wait)
    req->on_wait(reason, ms, req->on_wait_ud);
  sleep_ms_cancellable((int)ms, req->cancel_flag);
}

int cst_llm_gemini_chat_stream(const cst_llm_request_t *req, char *err,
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

  char *body = cst_llm_gemini_build_body(req);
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

  gem_sse_t s;
  memset(&s, 0, sizeof(s));
  s.req = req;
  s.st = st;
  s.t0 = os_now_ms();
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

  char url[1200];
  stream_url(req->api_base, req->model, url, sizeof(url));
  struct curl_slist *hdrs = NULL;
  hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
  hdrs = curl_slist_append(hdrs, "Accept: text/event-stream");
  char auth[700];
  if (req->api_key && req->api_key[0]) {
    snprintf(auth, sizeof(auth), "x-goog-api-key: %s", req->api_key);
    hdrs = curl_slist_append(hdrs, auth);
  }

  const int retry_429_max = cst_retry_429_default();
  int attempt = 0;
  int n429 = 0;
  for (;;) {
    if (req->request_gate && !req->request_gate(req->request_gate_ud)) {
      snprintf(err, err_sz, "budget: worker request budget exhausted");
      ret = -1;
      break;
    }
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
    if (s.rec) {
      fclose(s.rec);
      s.rec = NULL;
    }

    if (s.stopped && !flag_set(req->cancel_flag)) {
      ret = 0;
      break;
    }
    if (flag_set(req->cancel_flag)) {
      snprintf(err, err_sz, "cancelled");
      ret = -1;
      break;
    }
    if (http == 429 && !s.emitted_any && n429 < retry_429_max &&
        !flag_set(req->cancel_flag)) {
      long wait = cst_retry_backoff_ms_ex(n429, s.retry_after_ms,
                                          s.has_retry_after,
                                          (unsigned)(os_now_ms()) % 1000u);
      n429++;
      st->retries++;
      snprintf(st->error, sizeof(st->error),
               "rate limited (429) — waiting %.1fs before retry %d/%d",
               wait / 1000.0, n429, retry_429_max);
      rate_limit_sleep(wait, req, "429");
      if (flag_set(req->cancel_flag) || flag_set(req->stop_flag))
        break;
      continue;
    }
    if (!s.emitted_any && attempt < LLM_MAX_RETRIES && retryable(rc, http)) {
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
    if (rc == CURLE_OK && http < 400 && !s.done && !s.stopped &&
        !flag_set(req->cancel_flag)) {
      if (s.emitted_any) {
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
    }
    break;
  }
  curl_slist_free_all(hdrs);

finish:
  if (ret == 0) {
    if (s.line.len && !s.stopped)
      sse_feed(&s, "\n", 1);
    if (s.in_think) {
      emit_text(&s, "</think>", 8);
      s.in_think = 0;
    }
    calls_emit_all(&s);
    /* A successful stream with text/tools but no finishReason still counts. */
    if (!s.done && s.emitted_any)
      s.done = 1;
    if (ret == 0 && !s.done && !s.stopped &&
        strncmp(st->error, "stream cut off", 14) == 0) {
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
  sse_reset(&s);
  free(body);
  return ret;
}
