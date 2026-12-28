/* Anthropic Messages API (api_style = anthropic-messages).
 *
 * Wire: POST {base}/v1/messages with x-api-key + anthropic-version.
 * History stays in Hermit's OpenAI-shaped tool_calls_json; this file converts
 * to tool_use / tool_result blocks on the way out and back. agent_loop
 * callbacks (on_delta / on_native_tool) are unchanged.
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
#define ANTHROPIC_VERSION "2023-06-01"

/* --- request body -------------------------------------------------------- */

static size_t wire_tool_cap(const cst_llm_request_t *req) {
  size_t cap = req->tool_out_cap ? req->tool_out_cap : (size_t)CST_DEFAULT_TOOL_OUT_CAP;
  return cap;
}

static cJSON *clean_string(const char *s, size_t cap) {
  char *san = cst_utf8_cap_middle(s ? s : "", cap, NULL, NULL);
  cJSON *o = cJSON_CreateString(san ? san : "");
  free(san);
  return o;
}

static cJSON *clean_text_item(const char *s) {
  char *san = cst_utf8_sanitize(s ? s : "", s ? strlen(s) : 0, NULL);
  cJSON *o = cJSON_CreateString(san ? san : "");
  free(san);
  return o;
}

static void messages_url(const char *base, char *out, size_t n) {
  size_t l = base ? strlen(base) : 0;
  while (l && base[l - 1] == '/')
    l--;
  if (l >= 3 && strncmp(base + l - 3, "/v1", 3) == 0)
    snprintf(out, n, "%.*s/messages", (int)l, base);
  else
    snprintf(out, n, "%.*s/v1/messages", (int)l, base ? base : "");
}

static cJSON *openai_tools_to_anthropic(cJSON *openai) {
  cJSON *out = cJSON_CreateArray();
  if (!cJSON_IsArray(openai))
    return out;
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
      cJSON_AddItemToObject(o, "input_schema", cJSON_Duplicate(params, 1));
    else {
      cJSON *schema = cJSON_AddObjectToObject(o, "input_schema");
      cJSON_AddStringToObject(schema, "type", "object");
      cJSON_AddObjectToObject(schema, "properties");
    }
    cJSON_AddItemToArray(out, o);
  }
  return out;
}

static cJSON *tool_use_from_openai_call(const cJSON *tc) {
  const cJSON *id = cJSON_GetObjectItemCaseSensitive(tc, "id");
  const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
  const cJSON *name = cJSON_GetObjectItemCaseSensitive(fn, "name");
  const cJSON *args = cJSON_GetObjectItemCaseSensitive(fn, "arguments");
  if (!cJSON_IsString(id) || !cJSON_IsString(name))
    return NULL;
  cJSON *block = cJSON_CreateObject();
  cJSON_AddStringToObject(block, "type", "tool_use");
  cJSON_AddStringToObject(block, "id", id->valuestring);
  cJSON_AddStringToObject(block, "name", name->valuestring);
  cJSON *input = NULL;
  if (cJSON_IsString(args) && args->valuestring[0])
    input = cJSON_Parse(args->valuestring);
  if (!cJSON_IsObject(input)) {
    cJSON_Delete(input);
    input = cJSON_CreateObject();
  }
  cJSON_AddItemToObject(block, "input", input);
  return block;
}

static void mark_cache(cJSON *block, const char *ttl) {
  if (!cJSON_IsObject(block) ||
      cJSON_GetObjectItemCaseSensitive(block, "cache_control"))
    return;
  cJSON *cc = cJSON_AddObjectToObject(block, "cache_control");
  cJSON_AddStringToObject(cc, "type", "ephemeral");
  if (ttl && ttl[0])
    cJSON_AddStringToObject(cc, "ttl", ttl);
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

static cJSON *image_block(const cst_llm_request_t *req,
                          const cst_attachment_t *a, size_t *budget, char *why,
                          size_t why_sz) {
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
  cJSON_AddStringToObject(p, "type", "image");
  cJSON *src = cJSON_AddObjectToObject(p, "source");
  cJSON_AddStringToObject(src, "type", "base64");
  cJSON_AddStringToObject(src, "media_type", mime[0] ? mime : "image/png");
  cJSON_AddStringToObject(src, "data", b64);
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

static void add_text_block(cJSON *parts, const char *text) {
  if (!text || !text[0])
    return;
  cJSON *p = cJSON_CreateObject();
  cJSON_AddStringToObject(p, "type", "text");
  cJSON_AddItemToObject(p, "text", clean_text_item(text));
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
    char why[256]; /* match err[] in image_block/document_text (-Wformat-truncation) */
    char path_note[OS_PATH_MAX + 256];
    cst_attach_path_note(req->session_path, a, path_note, sizeof(path_note));
    if (cst_attach_is_image(a)) {
      if (img_off) {
        cst_buf_t b = {0};
        cst_buf_printf(&b, "%s [image \"%s\" omitted: %s]", path_note,
                       a->name, img_off);
        add_text_block(parts, b.buf);
        cst_buf_free(&b);
        continue;
      }
      cJSON *p = image_block(req, a, img_budget, why, sizeof(why));
      if (p) {
        cJSON_AddItemToArray(parts, p);
        add_text_block(parts, path_note);
      } else {
        cst_buf_t b = {0};
        cst_buf_printf(&b, "%s [image \"%s\" omitted: %s]", path_note,
                       a->name, why);
        add_text_block(parts, b.buf);
        cst_buf_free(&b);
      }
    } else {
      char *doc = document_text(req, a, doc_budget, why, sizeof(why));
      if (doc) {
        add_text_block(parts, doc);
        free(doc);
      } else {
        cst_buf_t b = {0};
        cst_buf_printf(&b, "%s [document \"%s\" omitted: %s]", path_note,
                       a->name, why);
        add_text_block(parts, b.buf);
        cst_buf_free(&b);
      }
    }
  }
}

static cJSON *user_content(const cst_llm_request_t *req, const cst_message_t *m,
                           size_t *img_budget, size_t *doc_budget,
                           const char *img_off) {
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
  if (!has_img && !has_doc) {
    cJSON *s = clean_text_item(text);
    free(noted);
    return s;
  }
  cJSON *parts = cJSON_CreateArray();
  add_text_block(parts, text);
  add_attachments(req, parts, m, img_budget, doc_budget, img_off);
  free(noted);
  return parts;
}

static cJSON *assistant_content(const cst_message_t *m) {
  cJSON *parts = cJSON_CreateArray();
  if (m->content && m->content[0])
    add_text_block(parts, m->content);
  if (m->tool_calls_json && m->tool_calls_json[0]) {
    cJSON *tc = cJSON_Parse(m->tool_calls_json);
    if (cJSON_IsArray(tc)) {
      const cJSON *it;
      cJSON_ArrayForEach(it, tc) {
        cJSON *block = tool_use_from_openai_call(it);
        if (block)
          cJSON_AddItemToArray(parts, block);
      }
    }
    cJSON_Delete(tc);
  }
  if (cJSON_GetArraySize(parts) == 0) {
    /* Anthropic rejects empty content; a bare assistant turn needs text. */
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "type", "text");
    cJSON_AddStringToObject(p, "text", "");
    cJSON_AddItemToArray(parts, p);
  }
  return parts;
}

char *cst_llm_anthropic_build_body(const cst_llm_request_t *req) {
  if (!req || !req->model)
    return NULL;
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "model", req->model);
  cJSON_AddTrueToObject(root, "stream");
  int max_tok = req->max_tokens > 0 ? req->max_tokens : CST_DEFAULT_MAX_TOKENS;
  cJSON_AddNumberToObject(root, "max_tokens", max_tok);
  if (req->temperature > 0)
    cJSON_AddNumberToObject(root, "temperature", req->temperature);
  if (req->top_p > 0)
    cJSON_AddNumberToObject(root, "top_p", req->top_p);

  cst_buf_t sys = {0};
  cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
  size_t tcap = wire_tool_cap(req);
  size_t img_budget = CST_ATTACH_MAX_TOTAL;
  size_t doc_budget = CST_ATTACH_MAX_TOTAL;
  const char *img_off = req->images_off ? "this model does not take images" : NULL;
  cJSON *pending_user = NULL; /* open user message (tool_result and/or text) */
  int pending_tr_count = 0;   /* tool_result blocks sit at the front */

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
        pending_tr_count = 0;
        cJSON_AddStringToObject(pending_user, "role", "user");
        cJSON_AddArrayToObject(pending_user, "content");
      } else {
        /* Promote string content to a parts array before appending blocks. */
        cJSON *c = cJSON_GetObjectItemCaseSensitive(pending_user, "content");
        if (cJSON_IsString(c)) {
          cJSON *parts = cJSON_CreateArray();
          add_text_block(parts, c->valuestring);
          cJSON_ReplaceItemInObjectCaseSensitive(pending_user, "content",
                                                 parts);
        }
      }
      cJSON *parts = cJSON_GetObjectItemCaseSensitive(pending_user, "content");
      cJSON *tr = cJSON_CreateObject();
      cJSON_AddStringToObject(tr, "type", "tool_result");
      cJSON_AddStringToObject(tr, "tool_use_id", m->tool_call_id);
      cJSON_AddItemToObject(tr, "content", clean_string(m->content, tcap));
      cJSON_InsertItemInArray(parts, pending_tr_count++, tr);
      continue;
    }

    if (role == CST_ROLE_USER) {
      /* Anthropic forbids consecutive same-role messages: fold this user
       * (and any open tool_result run) into one user turn. */
      if (!pending_user) {
        pending_user = cJSON_CreateObject();
        cJSON_AddStringToObject(pending_user, "role", "user");
        pending_tr_count = 0;
        cJSON_AddItemToObject(pending_user, "content",
                              user_content(req, m, &img_budget, &doc_budget,
                                           img_off));
      } else {
        cJSON *c = cJSON_GetObjectItemCaseSensitive(pending_user, "content");
        if (cJSON_IsString(c)) {
          cJSON *parts = cJSON_CreateArray();
          add_text_block(parts, c->valuestring);
          cJSON_ReplaceItemInObjectCaseSensitive(pending_user, "content",
                                                 parts);
          c = parts;
        }
        if (!cJSON_IsArray(c)) {
          c = cJSON_CreateArray();
          cJSON_ReplaceItemInObjectCaseSensitive(pending_user, "content", c);
        }
        /* Append this user message's content into the open parts array. */
        cJSON *more = user_content(req, m, &img_budget, &doc_budget, img_off);
        if (cJSON_IsString(more)) {
          add_text_block(c, more->valuestring);
          cJSON_Delete(more);
        } else if (cJSON_IsArray(more)) {
          cJSON *it;
          while ((it = cJSON_DetachItemFromArray(more, 0)) != NULL)
            cJSON_AddItemToArray(c, it);
          cJSON_Delete(more);
        } else {
          cJSON_Delete(more);
        }
      }
      continue;
    }

    /* assistant: flush any open user first */
    if (pending_user) {
      cJSON_AddItemToArray(msgs, pending_user);
      pending_user = NULL;
      pending_tr_count = 0;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "role", "assistant");
    cJSON_AddItemToObject(o, "content", assistant_content(m));
    cJSON_AddItemToArray(msgs, o);
  }
  if (pending_user)
    cJSON_AddItemToArray(msgs, pending_user);

  if (sys.len) {
    char *sys_clean = cst_utf8_sanitize(sys.buf ? sys.buf : "", sys.len, NULL);
    if (req->cache_style == CST_CACHE_ANTHROPIC) {
      cJSON *arr = cJSON_CreateArray();
      cJSON *block = cJSON_CreateObject();
      cJSON_AddStringToObject(block, "type", "text");
      cJSON_AddStringToObject(block, "text", sys_clean ? sys_clean : "");
      mark_cache(block, req->cache_ttl);
      cJSON_AddItemToArray(arr, block);
      cJSON_AddItemToObject(root, "system", arr);
    } else {
      cJSON_AddStringToObject(root, "system", sys_clean ? sys_clean : "");
    }
    free(sys_clean);
  }
  cst_buf_free(&sys);

  if (req->enable_tools) {
    cJSON *tools = req->tools_json ? cJSON_Parse(req->tools_json)
                                   : cst_tools_schema_cfg(req->tool_cfg);
    cJSON *converted = openai_tools_to_anthropic(tools);
    cJSON_Delete(tools);
    if (cJSON_GetArraySize(converted) > 0) {
      cJSON_AddItemToObject(root, "tools", converted);
      cJSON *tc = cJSON_AddObjectToObject(root, "tool_choice");
      cJSON_AddStringToObject(tc, "type",
                              req->tool_choice_none ? "none" : "auto");
    } else {
      cJSON_Delete(converted);
    }
  }

  if (req->cache_style == CST_CACHE_ANTHROPIC) {
    /* Breakpoints on the last content block of the last user message. */
    int n = cJSON_GetArraySize(msgs);
    for (int i = n - 1; i >= 0; i--) {
      cJSON *m = cJSON_GetArrayItem(msgs, i);
      const cJSON *role = cJSON_GetObjectItemCaseSensitive(m, "role");
      if (!cJSON_IsString(role) || strcmp(role->valuestring, "user") != 0)
        continue;
      cJSON *c = cJSON_GetObjectItemCaseSensitive(m, "content");
      if (cJSON_IsString(c)) {
        cJSON *parts = cJSON_CreateArray();
        cJSON *block = cJSON_CreateObject();
        cJSON_AddStringToObject(block, "type", "text");
        cJSON_AddStringToObject(block, "text", c->valuestring);
        mark_cache(block, req->cache_ttl);
        cJSON_AddItemToArray(parts, block);
        cJSON_ReplaceItemInObjectCaseSensitive(m, "content", parts);
      } else if (cJSON_IsArray(c) && cJSON_GetArraySize(c) > 0) {
        mark_cache(cJSON_GetArrayItem(c, cJSON_GetArraySize(c) - 1),
                   req->cache_ttl);
      }
      break;
    }
  }

  char *out = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return out;
}

/* --- streaming ----------------------------------------------------------- */

typedef struct {
  char id[96];
  char name[96];
  cst_buf_t args;
  int open_fired;
  int emitted;
  int is_tool;
} block_t;

typedef struct {
  const cst_llm_request_t *req;
  cst_llm_stats_t *st;
  CURL *curl;
  cst_buf_t line;
  cst_buf_t errbody;
  block_t *blocks;
  int nblocks;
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
} anth_sse_t;

static int flag_set(volatile int *f) { return f && *f; }

static void emit_text(anth_sse_t *s, const char *t, size_t n) {
  if (!t || !n)
    return;
  s->emitted_any = 1;
  if (s->req->on_delta)
    s->req->on_delta(t, n, s->req->userdata);
}

static block_t *block_get(anth_sse_t *s, int index) {
  if (index < 0)
    return NULL;
  if (index >= s->cap) {
    int ncap = index + 4;
    block_t *nb = realloc(s->blocks, (size_t)ncap * sizeof(*nb));
    if (!nb)
      return NULL;
    for (int i = s->cap; i < ncap; i++)
      memset(&nb[i], 0, sizeof(nb[i]));
    s->blocks = nb;
    s->cap = ncap;
  }
  if (index >= s->nblocks)
    s->nblocks = index + 1;
  return &s->blocks[index];
}

static void block_emit(anth_sse_t *s, block_t *b) {
  if (!b || !b->is_tool || b->emitted || !b->name[0])
    return;
  if (!s->req->on_native_tool)
    return;
  const char *args = b->args.buf ? b->args.buf : "{}";
  cJSON *j = cJSON_Parse(args);
  int valid = cJSON_IsObject(j) || cJSON_IsArray(j);
  cJSON_Delete(j);
  s->req->on_native_tool(b->id, b->name, valid ? args : NULL, "",
                         s->req->userdata);
  b->emitted = 1;
  s->emitted_any = 1;
}

static void blocks_emit_all(anth_sse_t *s) {
  for (int i = 0; i < s->nblocks; i++)
    block_emit(s, &s->blocks[i]);
}

static void apply_usage(anth_sse_t *s, const cJSON *usage) {
  if (!cJSON_IsObject(usage) || !s->st)
    return;
  const cJSON *inn = cJSON_GetObjectItemCaseSensitive(usage, "input_tokens");
  const cJSON *out = cJSON_GetObjectItemCaseSensitive(usage, "output_tokens");
  const cJSON *cread =
      cJSON_GetObjectItemCaseSensitive(usage, "cache_read_input_tokens");
  const cJSON *cwrite =
      cJSON_GetObjectItemCaseSensitive(usage, "cache_creation_input_tokens");
  if (cJSON_IsNumber(inn))
    s->st->prompt_tokens = (long)inn->valuedouble;
  if (cJSON_IsNumber(out))
    s->st->completion_tokens = (long)out->valuedouble;
  if (cJSON_IsNumber(cread) || cJSON_IsNumber(cwrite))
    s->st->cache_reported = 1;
  if (cJSON_IsNumber(cread))
    s->st->cached_tokens = (long)cread->valuedouble;
  if (cJSON_IsNumber(cwrite))
    s->st->cache_write_tokens = (long)cwrite->valuedouble;
  long miss =
      s->st->prompt_tokens - s->st->cached_tokens - s->st->cache_write_tokens;
  s->st->cache_miss_tokens = miss > 0 ? miss : 0;
  s->last_tokens = s->st->prompt_tokens + s->st->completion_tokens;
  if (s->last_tokens <= 0)
    s->last_tokens = s->st->prompt_tokens;
}

static void map_stop_reason(anth_sse_t *s, const char *reason) {
  if (!s->st || !reason)
    return;
  if (strcmp(reason, "tool_use") == 0)
    snprintf(s->st->finish_reason, sizeof(s->st->finish_reason), "tool_calls");
  else if (strcmp(reason, "max_tokens") == 0)
    snprintf(s->st->finish_reason, sizeof(s->st->finish_reason), "length");
  else
    snprintf(s->st->finish_reason, sizeof(s->st->finish_reason), "%s",
             strcmp(reason, "end_turn") == 0 ? "stop" : reason);
}

static void handle_payload(anth_sse_t *s, const char *payload) {
  if (!payload || !payload[0])
    return;
  cJSON *root = cJSON_Parse(payload);
  if (!root)
    return;
  const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
  const char *t = cJSON_IsString(type) ? type->valuestring : "";

  if (strcmp(t, "error") == 0) {
    const cJSON *err = cJSON_GetObjectItemCaseSensitive(root, "error");
    const cJSON *msg = cJSON_GetObjectItemCaseSensitive(err, "message");
    if (cJSON_IsString(msg) && s->st)
      snprintf(s->st->error, sizeof(s->st->error), "%s", msg->valuestring);
  } else if (strcmp(t, "message_start") == 0) {
    const cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "message");
    apply_usage(s, cJSON_GetObjectItemCaseSensitive(msg, "usage"));
  } else if (strcmp(t, "content_block_start") == 0) {
    const cJSON *idx = cJSON_GetObjectItemCaseSensitive(root, "index");
    const cJSON *block = cJSON_GetObjectItemCaseSensitive(root, "content_block");
    const cJSON *bt = cJSON_GetObjectItemCaseSensitive(block, "type");
    int index = cJSON_IsNumber(idx) ? (int)idx->valuedouble : -1;
    block_t *b = block_get(s, index);
    if (b && cJSON_IsString(bt)) {
      if (strcmp(bt->valuestring, "tool_use") == 0) {
        b->is_tool = 1;
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(block, "id");
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(block, "name");
        if (cJSON_IsString(id))
          snprintf(b->id, sizeof(b->id), "%s", id->valuestring);
        if (cJSON_IsString(name))
          snprintf(b->name, sizeof(b->name), "%s", name->valuestring);
        if (!b->open_fired && s->req->on_native_open) {
          s->req->on_native_open(index, b->id, b->name, s->req->userdata);
          b->open_fired = 1;
        }
      } else if (strcmp(bt->valuestring, "thinking") == 0) {
        if (!s->in_think) {
          emit_text(s, "<think>", 7);
          s->in_think = 1;
        }
      }
    }
  } else if (strcmp(t, "content_block_delta") == 0) {
    const cJSON *idx = cJSON_GetObjectItemCaseSensitive(root, "index");
    const cJSON *delta = cJSON_GetObjectItemCaseSensitive(root, "delta");
    const cJSON *dt = cJSON_GetObjectItemCaseSensitive(delta, "type");
    int index = cJSON_IsNumber(idx) ? (int)idx->valuedouble : -1;
    block_t *b = block_get(s, index);
    if (cJSON_IsString(dt)) {
      if (strcmp(dt->valuestring, "text_delta") == 0) {
        if (s->in_think) {
          emit_text(s, "</think>", 8);
          s->in_think = 0;
        }
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(delta, "text");
        if (cJSON_IsString(text) && text->valuestring[0])
          emit_text(s, text->valuestring, strlen(text->valuestring));
      } else if (strcmp(dt->valuestring, "input_json_delta") == 0 && b) {
        const cJSON *pj =
            cJSON_GetObjectItemCaseSensitive(delta, "partial_json");
        if (cJSON_IsString(pj) && pj->valuestring)
          cst_buf_puts(&b->args, pj->valuestring);
      } else if (strcmp(dt->valuestring, "thinking_delta") == 0) {
        if (!s->in_think) {
          emit_text(s, "<think>", 7);
          s->in_think = 1;
        }
        const cJSON *thinking =
            cJSON_GetObjectItemCaseSensitive(delta, "thinking");
        if (cJSON_IsString(thinking) && thinking->valuestring[0])
          emit_text(s, thinking->valuestring, strlen(thinking->valuestring));
      }
    }
  } else if (strcmp(t, "content_block_stop") == 0) {
    const cJSON *idx = cJSON_GetObjectItemCaseSensitive(root, "index");
    int index = cJSON_IsNumber(idx) ? (int)idx->valuedouble : -1;
    block_t *b = block_get(s, index);
    if (b && b->is_tool)
      block_emit(s, b);
    if (s->in_think) {
      emit_text(s, "</think>", 8);
      s->in_think = 0;
    }
  } else if (strcmp(t, "message_delta") == 0) {
    const cJSON *delta = cJSON_GetObjectItemCaseSensitive(root, "delta");
    const cJSON *sr = cJSON_GetObjectItemCaseSensitive(delta, "stop_reason");
    if (cJSON_IsString(sr) && sr->valuestring[0])
      map_stop_reason(s, sr->valuestring);
    apply_usage(s, cJSON_GetObjectItemCaseSensitive(root, "usage"));
  } else if (strcmp(t, "message_stop") == 0) {
    s->done = 1;
    if (s->in_think) {
      emit_text(s, "</think>", 8);
      s->in_think = 0;
    }
    blocks_emit_all(s);
  }

  cJSON_Delete(root);
}

static int sse_feed(anth_sse_t *s, const char *data, size_t n) {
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
  anth_sse_t *s = userdata;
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
  anth_sse_t *s = ud;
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
  anth_sse_t *s = clientp;
  return (flag_set(s->req->cancel_flag) || flag_set(s->req->stop_flag)) ? 1 : 0;
}

static void sse_reset(anth_sse_t *s) {
  for (int i = 0; i < s->nblocks; i++)
    cst_buf_free(&s->blocks[i].args);
  free(s->blocks);
  s->blocks = NULL;
  s->nblocks = s->cap = 0;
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
}

static void trace_path(const char *dir, int seq, const char *ext, char *out,
                       size_t n) {
  snprintf(out, n, "%s/%04d.%s", dir, seq, ext);
}

static void format_http_error(anth_sse_t *s, long http, char *err,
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

static int replay_run(anth_sse_t *s, const char *dir, int seq, char *err,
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

int cst_llm_anthropic_chat_stream(const cst_llm_request_t *req, char *err,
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

  char *body = cst_llm_anthropic_build_body(req);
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

  anth_sse_t s;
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

  char url[1024];
  messages_url(req->api_base, url, sizeof(url));
  struct curl_slist *hdrs = NULL;
  hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
  hdrs = curl_slist_append(hdrs, "Accept: text/event-stream");
  hdrs = curl_slist_append(hdrs, "anthropic-version: " ANTHROPIC_VERSION);
  char auth[700];
  if (req->api_key && req->api_key[0]) {
    snprintf(auth, sizeof(auth), "x-api-key: %s", req->api_key);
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
      /* emitted_any is sticky across sse_reset() here; never resend once the
       * caller already received deltas or tool calls. ret=-1 also skips the
       * finish: flush of partial tool blocks. */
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
    blocks_emit_all(&s);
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
