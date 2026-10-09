/* WebUI: the HTTP + SSE front end (see include/cst_webui.h).
 *
 * Threading: every HTTP connection runs on its own thread (src/http_srv.c),
 * a turn runs on its own worker thread, and the agent itself is only ever
 * touched from the turn thread or while holding w->mu. The hooks the agent
 * calls live on the turn thread: they append to the event ring, wake the
 * event-stream threads and, for permission/ask_user, block until the
 * browser answers (or the timeout denies it). Nothing in the engine was
 * changed to make this work - the hooks are the interface the TUI uses too. */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_agent.h"
#include "cst_attach.h"
#include "cst_http.h"
#include "cst_models.h"
#include "cst_provider_switch.h"
#include "cst_tools.h"
#include "cst_util.h"
#include "cst_web_md.h"
#include "cst_webui.h"
#include "cJSON.h"
#include "os_compat.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WUI_RING 2000
#define WUI_TOOL_OUT 32768
#define WUI_ASK_MAX 1024

typedef struct {
  const char *name;
  const char *ctype;
  const unsigned char *data;
  size_t len;
} wui_asset_t;

#include "web_assets.inc"

typedef struct wui_sse {
  struct wui *w;
  cst_http_conn_t *c;
  uint64_t cursor;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int closed;
  struct wui_sse *next;
} wui_sse_t;

typedef struct wui {
  cst_agent_t *agent;
  cst_http_server_t *srv;
  char host[64];
  char token[64];
  int need_auth;
  const char *root; /* --web-dev: serve assets from disk */
  int perm_timeout_s;

  pthread_mutex_t mu;
  pthread_cond_t cv; /* permission / ask_user answers */
  cst_web_md_t *md; /* live markdown for the running turn */
  /* event ring */
  uint64_t seq;
  struct {
    uint64_t seq;
    char *frame;
  } ring[WUI_RING];
  wui_sse_t *subs;

  int busy;
  int op_busy;     /* a session/workspace/undo/compact/attach call runs */
  int turn_live;   /* the turn thread still uses w; cleared as it exits */
  uint64_t req_id; /* permission/ask id counter */
  uint64_t perm_id;
  int perm_active, perm_answer;
  uint64_t ask_id;
  int ask_active, ask_rc; /* ask_rc: 0 pending, 1 answered, -1 dismissed */
  uint64_t pending_seq; /* event of the open permission/ask_user, 0 = none */
  char ask_ans[WUI_ASK_MAX];

  /* turn thread only: the tail of a UTF-8 sequence split across deltas,
   * [0] think_delta, [1] assistant_delta */
  cst_utf8_hold_t carry[2];

  volatile int stopping;
} wui_t;

/* --- events --------------------------------------------------------------- */

static uint64_t wui_first_seq(const wui_t *w) {
  return w->seq > WUI_RING ? w->seq - WUI_RING + 1 : 1;
}

/* Owns data (a cJSON object). Returns the event's seq, 0 when dropped. */
static uint64_t wui_emit(wui_t *w, const char *type, cJSON *data) {
  if (!data)
    data = cJSON_CreateObject();
  if (!data)
    return 0;
  cJSON_AddStringToObject(data, "type", type);
  /* the seq in the payload must match the SSE id, so it is taken under mu */
  pthread_mutex_lock(&w->mu);
  cJSON_AddNumberToObject(data, "seq", (double)(w->seq + 1));
  char *json = cJSON_PrintUnformatted(data);
  cJSON_Delete(data);
  cst_buf_t f = {0};
  if (json)
    cst_buf_printf(&f, "event: %s\ndata: %s\n\n", type, json);
  free(json);
  if (!f.buf) {
    pthread_mutex_unlock(&w->mu);
    cst_buf_free(&f);
    return 0;
  }
  uint64_t seq = ++w->seq;
  int slot = (int)(seq % WUI_RING);
  free(w->ring[slot].frame);
  w->ring[slot].frame = f.buf; /* stolen */
  w->ring[slot].seq = seq;
  f.buf = NULL;
  for (wui_sse_t *s = w->subs; s; s = s->next)
    pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&w->mu);
  cst_buf_free(&f);
  return seq;
}

static void wui_set_pending(wui_t *w, uint64_t seq) {
  pthread_mutex_lock(&w->mu);
  w->pending_seq = seq;
  pthread_mutex_unlock(&w->mu);
}

static void wui_emit_str(wui_t *w, const char *type, const char *key,
                         const char *val) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return;
  cJSON_AddStringToObject(o, key, val ? val : "");
  wui_emit(w, type, o);
}

static void wui_emit_text(wui_t *w, const char *type, const char *text,
                          size_t len) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return;
  char *s = malloc(len + 1);
  if (!s) {
    cJSON_Delete(o);
    return;
  }
  memcpy(s, text, len);
  s[len] = 0;
  cJSON_AddStringToObject(o, "text", s);
  free(s);
  wui_emit(w, type, o);
}

/* A JSON string with half a character turns into U+FFFD in the browser:
 * hold an incomplete trailing sequence until the next delta completes it. */
static void wui_emit_stream(wui_t *w, int k, const char *type,
                            const char *text, size_t len) {
  size_t n = 0;
  char *s = cst_utf8_hold_feed(&w->carry[k], text, len, &n);
  if (s && n)
    wui_emit_text(w, type, s, n);
  free(s);
}

static void wui_reset_carry(wui_t *w) {
  w->carry[0].n = w->carry[1].n = 0;
}

/* --- state --------------------------------------------------------------- */

/* Whether provider has a key and where it comes from: "saved", the env
 * variable's name, or "session" (given for this run only). The key itself
 * never leaves this function. */
static int key_source(const cst_agent_config_t *cfg, const char *provider,
                      char *from, size_t from_sz) {
  char k[512];
  const char *src = NULL;
  int found = cst_creds_resolve(provider, k, sizeof(k), &src) == 0;
  int cur = cfg && strcmp(cfg->provider, provider) == 0;
  int has = cur ? cfg->api_key[0] != 0 : found;
  if (!has)
    from[0] = 0;
  else if (cur && (!found || strcmp(k, cfg->api_key) != 0))
    snprintf(from, from_sz, "session");
  else
    snprintf(from, from_sz, "%s", src ? src : "saved");
  memset(k, 0, sizeof(k));
  return has;
}

static void model_info_json(cJSON *o, const char *provider,
                            const char *model) {
  cst_model_info_t mi;
  cst_model_info(provider, model, &mi);
  char label[48];
  cst_model_info_label(&mi, label, sizeof(label));
  cJSON_AddStringToObject(o, "label", label);
  cJSON_AddNumberToObject(o, "context", (double)mi.context);
  if (mi.vision < 0)
    cJSON_AddNullToObject(o, "vision");
  else
    cJSON_AddBoolToObject(o, "vision", mi.vision == 1);
  cJSON_AddBoolToObject(o, "reasoning", mi.reasoning != 0);
  cJSON_AddStringToObject(o, "source", mi.source);
  if (mi.has_price) {
    cJSON *p = cJSON_AddObjectToObject(o, "price");
    if (p) {
      cJSON_AddStringToObject(p, "currency", mi.price.currency);
      cJSON_AddNumberToObject(p, "miss", mi.price.miss);
      cJSON_AddNumberToObject(p, "hit", mi.price.hit);
      cJSON_AddNumberToObject(p, "out", mi.price.out);
    }
  }
}

static void usage_json(cJSON *u, const cst_usage_t *s) {
  cJSON_AddNumberToObject(u, "requests", s->requests);
  cJSON_AddNumberToObject(u, "prompt_tokens", (double)s->prompt);
  cJSON_AddNumberToObject(u, "completion_tokens", (double)s->out);
  cJSON_AddNumberToObject(u, "cached_tokens", (double)s->cached);
  cJSON_AddNumberToObject(u, "cache_miss_tokens", (double)s->miss);
  cJSON_AddNumberToObject(u, "cost", s->cost);
  cJSON_AddBoolToObject(u, "priced", s->priced != 0);
  cJSON_AddStringToObject(u, "currency", s->currency);
}

static cJSON *wui_state_new(wui_t *w) {
  const cst_agent_config_t *cfg = cst_agent_config(w->agent);
  cJSON *o = cJSON_CreateObject();
  if (!o || !cfg) {
    cJSON_Delete(o);
    return NULL;
  }
  char sid[128] = "";
  cst_agent_session_id(w->agent, sid, sizeof(sid));
  cst_usage_t sess = {0}, turn = {0};
  cst_agent_usage(w->agent, &sess, &turn);
  cJSON_AddStringToObject(o, "protocol", "cst-webui/1");
  cJSON_AddStringToObject(o, "workspace", cfg->workspace_root);
  cJSON_AddStringToObject(o, "session", sid);
  cJSON_AddStringToObject(o, "provider", cfg->provider);
  cJSON_AddStringToObject(o, "model", cfg->model);
  cJSON_AddStringToObject(o, "effort", cfg->effort);
  cJSON_AddStringToObject(o, "approval", cst_approval_name(cfg->approval));
  cJSON_AddStringToObject(o, "protocol_tools", cst_protocol_name(cfg->protocol));
  cJSON_AddBoolToObject(o, "plan_mode", cfg->plan_mode);
  cJSON_AddBoolToObject(o, "status_busy", w->busy);
  cJSON_AddStringToObject(o, "todo", cst_agent_todo(w->agent)
                                       ? cst_agent_todo(w->agent)
                                       : "");
  cJSON_AddNumberToObject(o, "context_tokens",
                          (double)cst_agent_last_prompt_tokens(w->agent));
  cJSON_AddBoolToObject(o, "undo_available",
                        cst_agent_undo_available(w->agent) != 0);
  cJSON *u = cJSON_AddObjectToObject(o, "usage");
  if (u)
    usage_json(u, &sess);
  u = cJSON_AddObjectToObject(o, "turn_usage");
  if (u)
    usage_json(u, &turn);
  cJSON_AddStringToObject(o, "api_base", cfg->api_base);
  char from[64];
  cJSON_AddBoolToObject(o, "key_set",
                        key_source(cfg, cfg->provider, from, sizeof(from)));
  cJSON_AddStringToObject(o, "key_from", from);
  cJSON *mi = cJSON_AddObjectToObject(o, "model_info");
  if (mi)
    model_info_json(mi, cfg->provider, cfg->model);
  cJSON_AddBoolToObject(o, "effort_applies",
                        cst_effort_wire(cfg->provider, cfg->model,
                                        cfg->effort) != NULL);
  /* 1 yes, 0 no, -1 not known */
  cJSON_AddNumberToObject(o, "sees_images", cst_agent_sees_images(w->agent));
  cJSON_AddNumberToObject(o, "max_steps", cfg->max_steps);
  cJSON_AddStringToObject(o, "tool_profile",
                          cst_tool_profile_name(cfg->tool_profile));
  cJSON_AddNumberToObject(o, "perm_timeout",
                          w->perm_timeout_s > 0 ? w->perm_timeout_s : 600);
  cJSON *imgs = cJSON_AddArrayToObject(o, "pending_images");
  int n = cst_agent_pending_count(w->agent);
  for (int i = 0; i < n && imgs; i++) {
    char line[160];
    if (cst_agent_pending_describe(w->agent, i, line, sizeof(line)) == 0)
      cJSON_AddItemToArray(imgs, cJSON_CreateString(line));
  }
  return o;
}

static void wui_emit_state(wui_t *w) {
  cJSON *o = wui_state_new(w);
  if (o)
    wui_emit(w, "state", o);
}

/* --- session -------------------------------------------------------------- */

static cJSON *msg_json(const cst_message_t *m) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  const char *role = "user";
  switch (m->role) {
  case CST_ROLE_SYSTEM: role = "system"; break;
  case CST_ROLE_ASSISTANT: role = "assistant"; break;
  case CST_ROLE_TOOL: role = "tool"; break;
  default: role = "user"; break;
  }
  cJSON_AddStringToObject(o, "role", role);
  cJSON_AddStringToObject(o, "content", m->content ? m->content : "");
  if (m->role == CST_ROLE_ASSISTANT && m->content && m->content[0]) {
    char *html = cst_web_md_html(m->content, strlen(m->content));
    if (html) {
      cJSON_AddStringToObject(o, "html", html);
      free(html);
    }
  }
  if (m->reasoning && m->reasoning[0])
    cJSON_AddStringToObject(o, "reasoning", m->reasoning);
  if (m->tool_call_id[0])
    cJSON_AddStringToObject(o, "tool_call_id", m->tool_call_id);
  if (m->tool_name[0])
    cJSON_AddStringToObject(o, "tool_name", m->tool_name);
  if (m->tool_calls_json && m->tool_calls_json[0]) {
    cJSON *tc = cJSON_Parse(m->tool_calls_json);
    if (tc) {
      cJSON_AddItemToObject(o, "tool_calls", tc);
    }
  }
  if (m->nattach > 0) {
    cJSON *arr = cJSON_AddArrayToObject(o, "attach");
    for (int i = 0; arr && i < m->nattach; i++) {
      cJSON *a = cJSON_CreateObject();
      if (!a)
        continue;
      cJSON_AddStringToObject(a, "name", m->attach[i].name);
      cJSON_AddStringToObject(a, "mime", m->attach[i].mime);
      cJSON_AddStringToObject(a, "rel", m->attach[i].rel);
      cJSON_AddNumberToObject(a, "bytes", (double)m->attach[i].bytes);
      cJSON_AddItemToArray(arr, a);
    }
  }
  return o;
}

static char *wui_session_json(wui_t *w, int from) {
  cst_session_t *s = cst_agent_session(w->agent);
  if (!s)
    return NULL;
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return NULL;
  cJSON *arr = cJSON_AddArrayToObject(root, "messages");
  cst_session_lock(s);
  int n = cst_session_count(s);
  for (int i = from; i < n; i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (!m)
      continue;
    cJSON *j = msg_json(m);
    if (j && arr)
      cJSON_AddItemToArray(arr, j);
    else
      cJSON_Delete(j);
  }
  cst_session_unlock(s);
  char *out = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return out;
}

/* --- hooks --------------------------------------------------------------- */

static int wui_md_emit(const char *html, size_t len, void *ud) {
  wui_t *w = ud;
  if (len)
    wui_emit_text(w, "assistant_html", html, len);
  return 0;
}

static void on_status(const char *msg, void *ud) {
  wui_emit_str((wui_t *)ud, "status", "message", msg);
}

static void on_assistant_delta(const char *text, size_t len, void *ud) {
  wui_t *w = ud;
  if (!w->md)
    w->md = cst_web_md_new(wui_md_emit, w);
  if (w->md)
    cst_web_md_feed(w->md, text, len);
  wui_emit_stream(w, 1, "assistant_delta", text, len);
}

static void on_think_delta(const char *text, size_t len, void *ud) {
  wui_emit_stream((wui_t *)ud, 0, "think_delta", text, len);
}

static cJSON *call_json(const ctl_tool_call_t *call) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  cJSON_AddStringToObject(o, "id", call->id);
  cJSON_AddStringToObject(o, "name", call->name);
  cJSON *args = cJSON_AddObjectToObject(o, "args");
  for (int i = 0; args && i < call->nargs; i++) {
    cJSON *v = cJSON_CreateString(call->args[i].value ? call->args[i].value : "");
    if (v)
      cJSON_AddItemToObject(args, call->args[i].key, v);
  }
  return o;
}

static void on_tool_event(const char *phase, const ctl_tool_call_t *call,
                          const char *detail, void *ud) {
  wui_t *w = ud;
  cJSON *o = call ? call_json(call) : cJSON_CreateObject();
  if (!o)
    return;
  cJSON_AddStringToObject(o, "phase", phase ? phase : "");
  if (detail)
    cJSON_AddStringToObject(o, "detail", detail);
  wui_emit(w, "tool", o);
}

static void on_tool_result(const ctl_tool_call_t *call, const char *out,
                           size_t len, int exit_code, void *ud) {
  wui_t *w = ud;
  cJSON *o = call ? call_json(call) : cJSON_CreateObject();
  if (!o)
    return;
  size_t shown = len > WUI_TOOL_OUT ? WUI_TOOL_OUT : len;
  char *s = malloc(shown + 1);
  if (!s) {
    cJSON_Delete(o);
    return;
  }
  memcpy(s, out, shown);
  s[shown] = 0;
  cJSON_AddStringToObject(o, "out", s);
  cJSON_AddBoolToObject(o, "truncated", len > shown);
  cJSON_AddNumberToObject(o, "bytes", (double)len);
  free(s);
  cJSON_AddNumberToObject(o, "exit", exit_code);
  wui_emit(w, "tool_result", o);
}

static void on_todo(const char *text, void *ud) {
  wui_emit_str((wui_t *)ud, "todo", "text", text ? text : "");
}

static int wui_wait_permission(wui_t *w, const char *tool, const char *detail,
                               const char *preview) {
  pthread_mutex_lock(&w->mu);
  w->req_id++;
  uint64_t id = w->req_id;
  w->perm_id = id;
  w->perm_active = 1;
  w->perm_answer = -1;
  int has_client = w->subs != NULL;
  pthread_mutex_unlock(&w->mu);

  int timeout = w->perm_timeout_s > 0 ? w->perm_timeout_s : 600;
  /* Nobody is watching: do not hang the turn for ten minutes. */
  if (!has_client)
    timeout = 3;
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddNumberToObject(o, "id", (double)id);
    cJSON_AddStringToObject(o, "tool", tool ? tool : "tool");
    cJSON_AddStringToObject(o, "detail", detail ? detail : "");
    cJSON_AddStringToObject(o, "preview", preview ? preview : "");
    cJSON_AddBoolToObject(o, "sandbox", detail &&
                                           strncmp(detail, CST_PERM_SANDBOX,
                                                   strlen(CST_PERM_SANDBOX)) ==
                                               0);
    cJSON_AddNumberToObject(o, "timeout", timeout);
    wui_set_pending(w, wui_emit(w, "permission", o));
  }
  int answer = CST_PERM_DENY;
  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += timeout;
  pthread_mutex_lock(&w->mu);
  for (;;) {
    if (w->perm_active && w->perm_id == id && w->perm_answer >= 0) {
      answer = w->perm_answer;
      w->perm_active = 0;
      break;
    }
    if (w->stopping)
      break;
    int rc = pthread_cond_timedwait(&w->cv, &w->mu, &deadline);
    if (rc != 0) {
      w->perm_active = 0;
      break;
    }
  }
  w->perm_active = 0;
  w->pending_seq = 0;
  pthread_mutex_unlock(&w->mu);
  cJSON *e = cJSON_CreateObject();
  if (e) {
    cJSON_AddNumberToObject(e, "id", (double)id);
    cJSON_AddNumberToObject(e, "answer", answer);
    wui_emit(w, "permission_done", e);
  }
  return answer;
}

static int on_permission(const char *tool_name, const char *detail,
                         const char *preview, void *ud) {
  return wui_wait_permission((wui_t *)ud, tool_name, detail, preview);
}

static int on_ask_user(const char *question, const char *options, char *ans,
                       size_t ans_sz, void *ud) {
  wui_t *w = ud;
  pthread_mutex_lock(&w->mu);
  w->req_id++;
  uint64_t id = w->req_id;
  w->ask_id = id;
  w->ask_active = 1;
  w->ask_rc = 0;
  w->ask_ans[0] = 0;
  int has_client = w->subs != NULL;
  pthread_mutex_unlock(&w->mu);

  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddNumberToObject(o, "id", (double)id);
    cJSON_AddStringToObject(o, "question", question ? question : "");
    cJSON *arr = cJSON_AddArrayToObject(o, "options");
    for (const char *p = options; arr && p && *p;) {
      const char *nl = strchr(p, '\n');
      size_t n = nl ? (size_t)(nl - p) : strlen(p);
      char *tmp = malloc(n + 1);
      if (tmp) {
        memcpy(tmp, p, n);
        tmp[n] = 0;
        cJSON_AddItemToArray(arr, cJSON_CreateString(tmp));
        free(tmp);
      }
      p = nl ? nl + 1 : NULL;
    }
    wui_set_pending(w, wui_emit(w, "ask_user", o));
  }
  int timeout = has_client ? 600 : 3;
  int rc = -1;
  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += timeout;
  pthread_mutex_lock(&w->mu);
  for (;;) {
    if (w->ask_active && w->ask_id == id && w->ask_rc != 0) {
      rc = w->ask_rc == 1 ? 0 : -1;
      snprintf(ans, ans_sz, "%s", w->ask_ans);
      w->ask_active = 0;
      break;
    }
    if (w->stopping)
      break;
    int wrc = pthread_cond_timedwait(&w->cv, &w->mu, &deadline);
    if (wrc != 0) {
      w->ask_active = 0;
      break;
    }
  }
  w->ask_active = 0;
  w->pending_seq = 0;
  pthread_mutex_unlock(&w->mu);
  return rc;
}

/* --- routes -------------------------------------------------------------- */

static int read_file_all(const char *path, char **out, size_t *out_len) {
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return -1;
  cst_buf_t b = {0};
  char tmp[8192];
  size_t n;
  while ((n = fread(tmp, 1, sizeof(tmp), fp)) > 0) {
    if (cst_buf_append(&b, tmp, n) != 0) {
      fclose(fp);
      cst_buf_free(&b);
      return -1;
    }
  }
  fclose(fp);
  size_t total = b.len;
  *out = cst_buf_steal(&b);
  if (!*out)
    return -1;
  *out_len = total;
  return 0;
}

static int wui_serve_file(cst_http_conn_t *c, wui_t *w, const char *path) {
  if (!w->root || !path || !path[0] || strstr(path, ".."))
    return -1;
  char full[4096];
  const char *rel = path[0] == '/' ? path + 1 : path;
  if (!rel[0])
    rel = "index.html";
  if (snprintf(full, sizeof(full), "%s/%s", w->root, rel) >=
      (int)sizeof(full))
    return -1;
  char *data = NULL;
  size_t len = 0;
  if (read_file_all(full, &data, &len) != 0)
    return -1;
  const char *ctype = "application/octet-stream";
  size_t n = strlen(rel);
  if (n > 5 && strcmp(rel + n - 5, ".html") == 0)
    ctype = "text/html; charset=utf-8";
  else if (n > 3 && strcmp(rel + n - 3, ".js") == 0)
    ctype = "text/javascript; charset=utf-8";
  else if (n > 4 && strcmp(rel + n - 4, ".css") == 0)
    ctype = "text/css; charset=utf-8";
  else if (n > 4 && strcmp(rel + n - 4, ".svg") == 0)
    ctype = "image/svg+xml";
  int rc = cst_http_send(c, 200, ctype, data, len);
  free(data);
  return rc;
}

static int wui_serve_asset(cst_http_conn_t *c, wui_t *w, const char *path) {
  const char *rel = path[0] == '/' ? path + 1 : path;
  if (!rel[0])
    rel = "index.html";
  if (w->root)
    return wui_serve_file(c, w, path);
  for (int i = 0; i < wui_asset_count; i++) {
    if (strcmp(wui_assets[i].name, rel) == 0)
      return cst_http_send(c, 200, wui_assets[i].ctype, wui_assets[i].data,
                           wui_assets[i].len);
  }
  return -1;
}

static int wui_auth(const cst_http_req_t *req, void *ud);

static int h_asset(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  /* Stored session images: /api/attach/<rel>. The name is validated before
   * it can touch the filesystem, and only the session's own directory is
   * reachable. */
  static const char prefix[] = "/api/attach/";
  if (strncmp(req->path, prefix, sizeof(prefix) - 1) == 0) {
    /* the fallback route is public (the page's own assets); images are not */
    if (wui_auth(req, w) != 0)
      return cst_http_send_err(c, 401, "unauthorized");
    const char *rel = req->path + sizeof(prefix) - 1;
    if (!cst_attach_rel_ok(rel))
      return -1;
    const char *sess = cst_agent_session_path(w->agent);
    char dir[OS_PATH_MAX], full[OS_PATH_MAX];
    if (!sess || cst_attach_dir(sess, dir, sizeof(dir)) != 0)
      return -1;
    if (snprintf(full, sizeof(full), "%s/%s", dir, rel) >= (int)sizeof(full))
      return -1;
    char *data = NULL;
    size_t len = 0;
    if (read_file_all(full, &data, &len) != 0)
      return -1;
    const char *ctype = "application/octet-stream";
    size_t n = strlen(rel);
    if (n > 4 && strcmp(rel + n - 4, ".png") == 0)
      ctype = "image/png";
    else if ((n > 4 && strcmp(rel + n - 4, ".jpg") == 0) ||
             (n > 5 && strcmp(rel + n - 5, ".jpeg") == 0))
      ctype = "image/jpeg";
    else if (n > 4 && strcmp(rel + n - 4, ".gif") == 0)
      ctype = "image/gif";
    else if (n > 5 && strcmp(rel + n - 5, ".webp") == 0)
      ctype = "image/webp";
    else if (n > 4 && strcmp(rel + n - 4, ".bmp") == 0)
      ctype = "image/bmp";
    int rc = cst_http_send(c, 200, ctype, data, len);
    free(data);
    return rc;
  }
  return wui_serve_asset(c, w, req->path);
}

/* --- API handlers -------------------------------------------------------- */

static int h_state(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  pthread_mutex_lock(&w->mu);
  cJSON *o = wui_state_new(w);
  pthread_mutex_unlock(&w->mu);
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  char *json = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  if (!json)
    return cst_http_send_err(c, 500, "out of memory");
  int rc = cst_http_send_json(c, 200, json);
  free(json);
  return rc;
}

static int h_session(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  char buf[32];
  int from = 0;
  if (cst_http_query(cst_http_request(c), "from", buf, sizeof(buf)) == 0)
    from = atoi(buf);
  if (from < 0)
    from = 0;
  char *json = wui_session_json(w, from);
  if (!json)
    return cst_http_send_err(c, 500, "out of memory");
  int rc = cst_http_send_json(c, 200, json);
  free(json);
  return rc;
}

static int h_events(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  wui_sse_t s;
  memset(&s, 0, sizeof(s));
  s.w = w;
  s.c = c;
  s.cursor = 0;
  char buf[32];
  if (cst_http_query(req, "since", buf, sizeof(buf)) == 0)
    s.cursor = (uint64_t)strtoull(buf, NULL, 10);
  else if (req->last_event_id)
    s.cursor = (uint64_t)strtoull(req->last_event_id, NULL, 10);
  pthread_mutex_init(&s.mu, NULL);
  pthread_cond_init(&s.cv, NULL);
  pthread_mutex_lock(&w->mu);
  /* 0 = a fresh client wants new events only; past the head = ids from an
   * earlier server process */
  if (s.cursor == 0 || s.cursor > w->seq) {
    s.cursor = w->seq;
    /* a page opened while a question waits must still get to answer it */
    if (w->pending_seq && w->pending_seq <= w->seq)
      s.cursor = w->pending_seq - 1;
  }
  if (s.cursor < wui_first_seq(w) - 1)
    s.cursor = wui_first_seq(w) - 1; /* too far behind: resume at the head */
  s.next = w->subs;
  w->subs = &s;
  pthread_mutex_unlock(&w->mu);

  if (cst_http_stream_begin(c, "text/event-stream; charset=utf-8") != 0) {
    goto done;
  }
  cst_http_stream_write(c, ": cst-agent webui\n\n", 19);
  for (;;) {
    if (cst_http_stopping(w->srv) || w->stopping || s.closed)
      break;
    cst_buf_t out = {0};
    pthread_mutex_lock(&w->mu);
    uint64_t last = w->seq;
    uint64_t first = wui_first_seq(w);
    int n = 0;
    for (uint64_t q = s.cursor + 1; q <= last && n < 256; q++) {
      if (q < first)
        continue;
      char *frame = w->ring[q % WUI_RING].frame;
      if (!frame)
        continue;
      cst_buf_printf(&out, "id: %llu\n%s", (unsigned long long)q, frame);
      n++;
      s.cursor = q;
    }
    pthread_mutex_unlock(&w->mu);
    if (n == 0) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_sec += 1;
      pthread_mutex_lock(&s.mu);
      if (!s.closed)
        pthread_cond_timedwait(&s.cv, &s.mu, &ts);
      pthread_mutex_unlock(&s.mu);
      cst_buf_free(&out);
      if (cst_http_stream_write(c, ": ping\n\n", 8) != 0)
        break;
      continue;
    }
    int rc = cst_http_stream_write(c, out.buf, out.len);
    cst_buf_free(&out);
    if (rc != 0)
      break;
  }
done:
  pthread_mutex_lock(&w->mu);
  wui_sse_t **pp = &w->subs;
  while (*pp && *pp != &s)
    pp = &(*pp)->next;
  if (*pp == &s)
    *pp = s.next;
  pthread_mutex_unlock(&w->mu);
  pthread_mutex_destroy(&s.mu);
  pthread_cond_destroy(&s.cv);
  return 0;
}

typedef struct {
  wui_t *w;
  char *prompt;
} wui_turn_t;

static void wui_end_turn(wui_t *w, int rc, const char *err) {
  /* Flush the markdown *outside* the lock: flushing emits the last HTML
   * chunks, and wui_emit takes w->mu itself. */
  pthread_mutex_lock(&w->mu);
  cst_web_md_t *md = w->md;
  w->md = NULL;
  w->busy = 0;
  pthread_mutex_unlock(&w->mu);
  if (md) {
    cst_web_md_finish(md);
    cst_web_md_free(md);
  }
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddNumberToObject(o, "rc", rc);
    cJSON_AddStringToObject(o, "error", err ? err : "");
    wui_emit(w, "turn_end", o);
  }
  wui_emit_state(w);
}

static void *wui_turn_main(void *arg) {
  wui_turn_t *t = arg;
  wui_t *w = t->w;
  cst_agent_hooks_t hooks;
  memset(&hooks, 0, sizeof(hooks));
  hooks.on_status = on_status;
  hooks.on_assistant_delta = on_assistant_delta;
  hooks.on_think_delta = on_think_delta;
  hooks.on_tool_event = on_tool_event;
  hooks.on_tool_result = on_tool_result;
  hooks.on_permission = on_permission;
  hooks.on_ask_user = on_ask_user;
  hooks.on_todo = on_todo;
  hooks.userdata = w;
  char err[512];
  err[0] = 0;
  wui_reset_carry(w);
  int rc = cst_agent_run_turn_ex(w->agent, t->prompt, &hooks, err, sizeof(err));
  wui_reset_carry(w); /* a dangling partial character is dropped */
  wui_end_turn(w, rc, err);
  free(t->prompt);
  free(t);
  pthread_mutex_lock(&w->mu);
  w->turn_live = 0;
  pthread_cond_broadcast(&w->cv);
  pthread_mutex_unlock(&w->mu);
  return NULL;
}

static int wui_start_turn(wui_t *w, const char *text, char *err, size_t err_sz) {
  pthread_mutex_lock(&w->mu);
  if (w->busy || w->op_busy) {
    pthread_mutex_unlock(&w->mu);
    snprintf(err, err_sz, w->busy ? "a turn is already running"
                                  : "another change is running");
    return -1;
  }
  w->busy = 1;
  if (w->md) {
    cst_web_md_free(w->md);
    w->md = NULL;
  }
  pthread_mutex_unlock(&w->mu);
  wui_turn_t *t = calloc(1, sizeof(*t));
  if (!t) {
    pthread_mutex_lock(&w->mu);
    w->busy = 0;
    pthread_mutex_unlock(&w->mu);
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  t->w = w;
  t->prompt = strdup(text ? text : "");
  if (!t->prompt) {
    free(t);
    pthread_mutex_lock(&w->mu);
    w->busy = 0;
    pthread_mutex_unlock(&w->mu);
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  pthread_t th;
  pthread_mutex_lock(&w->mu);
  w->turn_live = 1;
  pthread_mutex_unlock(&w->mu);
  if (pthread_create(&th, NULL, wui_turn_main, t) != 0) {
    free(t->prompt);
    free(t);
    pthread_mutex_lock(&w->mu);
    w->busy = 0;
    w->turn_live = 0;
    pthread_mutex_unlock(&w->mu);
    snprintf(err, err_sz, "cannot start the turn thread");
    return -1;
  }
  pthread_detach(th);
  wui_emit_state(w);
  return 0;
}

static int h_turn(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  cJSON *body = req->body_len ? cJSON_Parse(req->body) : NULL;
  const cJSON *text = body ? cJSON_GetObjectItem(body, "text") : NULL;
  if (!body || !cJSON_IsString(text)) {
    cJSON_Delete(body);
    return cst_http_send_err(c, 400, "expected {\"text\": \"...\"}");
  }
  char err[256] = "";
  int rc = wui_start_turn(w, text->valuestring, err, sizeof(err));
  cJSON_Delete(body);
  if (rc != 0)
    return cst_http_send_err(c, 409, err);
  return cst_http_send_str(c, 202, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

/* The agent is not locked: switching sessions, the workspace, undo, compact
 * and the pending images all change what a running turn reads. These run
 * one at a time and never during a turn. */
static int wui_claim(wui_t *w) {
  pthread_mutex_lock(&w->mu);
  int ok = !w->busy && !w->op_busy;
  if (ok)
    w->op_busy = 1;
  pthread_mutex_unlock(&w->mu);
  return ok ? 0 : -1;
}

static void wui_release(wui_t *w) {
  pthread_mutex_lock(&w->mu);
  w->op_busy = 0;
  pthread_mutex_unlock(&w->mu);
}

/* A copy of the config for a slow read (a model list fetch). Changes only
 * write it after claiming under mu, so none is half done while mu is held
 * and op_busy is clear; a running turn does not write these fields. */
static int wui_cfg_snapshot(wui_t *w, cst_agent_config_t *out) {
  pthread_mutex_lock(&w->mu);
  int ok = !w->op_busy;
  if (ok)
    *out = *cst_agent_config(w->agent);
  pthread_mutex_unlock(&w->mu);
  return ok ? 0 : -1;
}

static int wui_send_obj(cst_http_conn_t *c, int status, cJSON *o) {
  char *json = o ? cJSON_PrintUnformatted(o) : NULL;
  cJSON_Delete(o);
  if (!json)
    return cst_http_send_err(c, 500, "out of memory");
  int rc = cst_http_send_json(c, status, json);
  free(json);
  return rc;
}

static cJSON *wui_body(cst_http_conn_t *c) {
  const cst_http_req_t *req = cst_http_request(c);
  return req->body_len ? cJSON_ParseWithLength(req->body, req->body_len)
                       : NULL;
}

static int wui_model_ok(const cJSON *m) {
  if (!cJSON_IsString(m))
    return 0;
  size_t n = strlen(m->valuestring);
  if (n == 0 || n > 127)
    return 0;
  for (size_t i = 0; i < n; i++)
    if ((unsigned char)m->valuestring[i] < 0x21)
      return 0;
  return 1;
}

#define WUI_EXCLUSIVE(name)                                                    \
  static int name(cst_http_conn_t *c, void *ud) {                              \
    wui_t *w = ud;                                                             \
    if (wui_claim(w) != 0)                                                     \
      return cst_http_send_err(c, 409, "busy: wait for the running turn");     \
    int rc = name##_x(c, ud);                                                  \
    wui_release(w);                                                            \
    return rc;                                                                 \
  }

static int h_cancel(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cst_agent_request_cancel(w->agent);
  /* a turn parked on the gate or a question would not see the flag */
  pthread_mutex_lock(&w->mu);
  if (w->perm_active && w->perm_answer < 0)
    w->perm_answer = CST_PERM_DENY;
  if (w->ask_active && w->ask_rc == 0)
    w->ask_rc = -1;
  pthread_cond_broadcast(&w->cv);
  pthread_mutex_unlock(&w->mu);
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

static int h_permission(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  cJSON *body = req->body_len ? cJSON_Parse(req->body) : NULL;
  const cJSON *id = body ? cJSON_GetObjectItem(body, "id") : NULL;
  const cJSON *ans = body ? cJSON_GetObjectItem(body, "answer") : NULL;
  int ok = 0;
  if (cJSON_IsNumber(id) && cJSON_IsNumber(ans)) {
    int answer = (int)ans->valuedouble;
    if (answer >= CST_PERM_DENY && answer <= CST_PERM_ALWAYS_PREFIX) {
      pthread_mutex_lock(&w->mu);
      if (w->perm_active && w->perm_id == (uint64_t)id->valuedouble) {
        w->perm_answer = answer;
        pthread_cond_broadcast(&w->cv);
        ok = 1;
      }
      pthread_mutex_unlock(&w->mu);
    }
  }
  cJSON_Delete(body);
  if (!ok)
    return cst_http_send_err(c, 409, "no such permission request");
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

static int h_ask_user(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  cJSON *body = req->body_len ? cJSON_Parse(req->body) : NULL;
  const cJSON *id = body ? cJSON_GetObjectItem(body, "id") : NULL;
  const cJSON *text = body ? cJSON_GetObjectItem(body, "text") : NULL;
  const cJSON *dismissed = body ? cJSON_GetObjectItem(body, "dismiss") : NULL;
  int ok = 0;
  if (cJSON_IsNumber(id)) {
    pthread_mutex_lock(&w->mu);
    if (w->ask_active && w->ask_id == (uint64_t)id->valuedouble) {
      snprintf(w->ask_ans, sizeof(w->ask_ans), "%s",
               cJSON_IsString(text) ? text->valuestring : "");
      w->ask_rc = (dismissed && cJSON_IsTrue(dismissed)) ? -1 : 1;
      pthread_cond_broadcast(&w->cv);
      ok = 1;
    }
    pthread_mutex_unlock(&w->mu);
  }
  cJSON_Delete(body);
  if (!ok)
    return cst_http_send_err(c, 409, "no such question");
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

static int h_sessions(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_agent_config_t *cfg = cst_agent_config(w->agent);
  char (*ids)[128] = malloc(200 * sizeof(*ids)); /* handlers run in parallel */
  if (!ids)
    return cst_http_send_err(c, 500, "out of memory");
  int n = cst_agent_store_list(cfg->workspace_root, ids, 200);
  cJSON *root = cJSON_CreateObject();
  if (!root) {
    free(ids);
    return cst_http_send_err(c, 500, "out of memory");
  }
  char cur[128] = "";
  cst_agent_store_get_current(cfg->workspace_root, cur, sizeof(cur));
  cJSON_AddStringToObject(root, "current", cur);
  cJSON *arr = cJSON_AddArrayToObject(root, "sessions");
  for (int i = 0; arr && i < n; i++) {
    cst_session_info_t in;
    if (cst_agent_store_info(cfg->workspace_root, ids[i], &in) != 0)
      continue;
    cJSON *o = cJSON_CreateObject();
    if (!o)
      continue;
    cJSON_AddStringToObject(o, "id", in.id);
    cJSON_AddStringToObject(o, "title",
                            in.title[0] ? in.title : in.first_user);
    cJSON_AddNumberToObject(o, "messages", in.messages);
    cJSON_AddNumberToObject(o, "mtime", (double)in.mtime);
    cJSON_AddItemToArray(arr, o);
  }
  free(ids);
  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  int rc = cst_http_send_json(c, 200, json);
  free(json);
  return rc;
}

static int h_session_new_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  char id[128] = "";
  if (cst_agent_new_session(w->agent, id, sizeof(id)) != 0)
    return cst_http_send_err(c, 500, "cannot start a session");
  wui_emit_str(w, "session", "id", id);
  wui_emit_state(w);
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddStringToObject(o, "id", id);
  char *json = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  int rc = cst_http_send_json(c, 200, json);
  free(json);
  return rc;
}

/* POST /api/workspace {"path":"/abs/dir"} - re-root the agent. The session
 * store is per directory, so this always lands in a fresh session there. */
static int h_workspace_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  cJSON *j = req->body_len ? cJSON_Parse(req->body) : NULL;
  const cJSON *p = j ? cJSON_GetObjectItem(j, "path") : NULL;
  if (!cJSON_IsString(p) || !p->valuestring[0]) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "path is required");
  }
  char err[256] = "";
  int rc = cst_agent_set_workspace(w->agent, p->valuestring, err, sizeof(err));
  cJSON_Delete(j);
  if (rc != 0)
    return cst_http_send_err(c, 400, err[0] ? err : "cannot switch workspace");
  char id[128] = "";
  if (cst_agent_new_session(w->agent, id, sizeof(id)) != 0)
    return cst_http_send_err(c, 500, "cannot start a session there");
  wui_emit_str(w, "session", "id", id);
  wui_emit_state(w);
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddStringToObject(o, "id", id);
  char *json = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  rc = cst_http_send_json(c, 200, json);
  free(json);
  return rc;
}

static int h_session_switch_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  cJSON *j = req->body_len ? cJSON_Parse(req->body) : NULL;
  const cJSON *id = j ? cJSON_GetObjectItem(j, "id") : NULL;
  int rc = -2;
  if (cJSON_IsString(id))
    rc = cst_agent_switch_session(w->agent, id->valuestring);
  cJSON_Delete(j);
  if (rc != 0)
    return cst_http_send_err(c, 404, "no such session");
  wui_emit_state(w);
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

static int h_config(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cst_agent_config_t *cfg = cst_agent_config_mut(w->agent);
  const cst_http_req_t *req = cst_http_request(c);
  cJSON *j = req->body_len ? cJSON_Parse(req->body) : NULL;
  if (!j || !cfg) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "expected a JSON object");
  }
  /* everything is checked before anything changes */
  const cJSON *model = cJSON_GetObjectItem(j, "model");
  const cJSON *effort = cJSON_GetObjectItem(j, "effort");
  const cJSON *approval = cJSON_GetObjectItem(j, "approval");
  const cJSON *plan = cJSON_GetObjectItem(j, "plan_mode");
  const char *bad = NULL;
  if (cJSON_GetObjectItem(j, "provider"))
    bad = "切换提供商请用 POST /api/provider";
  else if (model && !wui_model_ok(model))
    bad = "模型名无效（1-127 个可见字符）";
  else if (effort && (!cJSON_IsString(effort) ||
                      !cst_effort_valid(effort->valuestring)))
    bad = "推理强度只能是 low / medium / high / max";
  int a = 0;
  if (!bad && approval && (!cJSON_IsString(approval) ||
                           cst_approval_parse(approval->valuestring, &a) != 0))
    bad = "审批模式只能是 ask / auto / yolo";
  if (!bad && plan && !cJSON_IsBool(plan))
    bad = "plan_mode 必须是 true 或 false";
  if (bad) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, bad);
  }
  /* the strings are read by the turn as it builds each request; approval
   * and plan mode may change mid-turn (say, to yolo at a pending gate) */
  int claimed = model || effort;
  if (claimed && wui_claim(w) != 0) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 409, "正在运行，等这一轮结束再改模型");
  }
  if (model)
    snprintf(cfg->model, sizeof(cfg->model), "%s", model->valuestring);
  if (effort)
    snprintf(cfg->effort, sizeof(cfg->effort), "%s", effort->valuestring);
  if (claimed)
    cst_settings_remember(cfg);
  if (approval) {
    cfg->approval = a;
    cfg->auto_approve = a == CST_APPROVAL_YOLO;
    if (a != CST_APPROVAL_YOLO) /* YOLO lasts for this run only */
      cst_settings_remember_approval(a);
  }
  if (plan)
    cfg->plan_mode = cJSON_IsTrue(plan) ? 1 : 0;
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddBoolToObject(o, "ok", 1);
    if (effort && !cst_effort_wire(cfg->provider, cfg->model, cfg->effort))
      cJSON_AddStringToObject(o, "warning", "当前模型不接受推理强度参数：已保存，"
                                            "换到支持的模型时生效");
  }
  cJSON_Delete(j);
  if (claimed)
    wui_release(w);
  wui_emit_state(w);
  return wui_send_obj(c, 200, o);
}

/* GET /api/providers: the presets, whether each has a key and from where.
 * Never the key itself. */
static int h_providers(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cst_agent_config_t *cfg = malloc(sizeof(*cfg));
  if (!cfg)
    return cst_http_send_err(c, 500, "out of memory");
  if (wui_cfg_snapshot(w, cfg) != 0) {
    free(cfg);
    return cst_http_send_err(c, 409, "正在切换设置，稍后再试");
  }
  cJSON *o = cJSON_CreateObject();
  if (!o) {
    free(cfg);
    return cst_http_send_err(c, 500, "out of memory");
  }
  cJSON_AddStringToObject(o, "current", cfg->provider);
  cJSON *arr = cJSON_AddArrayToObject(o, "providers");
  int n = cst_provider_count();
  for (int i = 0; arr && i < n; i++) {
    const cst_provider_t *p = cst_provider_at(i);
    cJSON *e = cJSON_CreateObject();
    if (!p || !e) {
      cJSON_Delete(e);
      continue;
    }
    int cur = strcmp(p->name, cfg->provider) == 0;
    cJSON_AddStringToObject(e, "name", p->name);
    cJSON_AddStringToObject(e, "api_base", cur ? cfg->api_base : p->api_base);
    cJSON_AddStringToObject(e, "model", cur ? cfg->model
                                            : (p->model ? p->model : ""));
    char from[64];
    cJSON_AddBoolToObject(e, "has_key",
                          key_source(cfg, p->name, from, sizeof(from)));
    cJSON_AddStringToObject(e, "key_from", from);
    cJSON_AddStringToObject(e, "key_env", p->key_env ? p->key_env : "");
    cJSON_AddStringToObject(e, "source", cst_provider_source(p));
    cJSON_AddBoolToObject(e, "current", cur);
    cJSON_AddItemToArray(arr, e);
  }
  memset(cfg->api_key, 0, sizeof(cfg->api_key));
  free(cfg);
  return wui_send_obj(c, 200, o);
}

/* GET /api/models[?refresh=1]: the picker list for the current provider.
 * A rejected key is a 401 that still carries the built-in names. */
static int h_models(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  char rf[8] = "";
  cst_http_query(req, "refresh", rf, sizeof(rf));
  cst_agent_config_t *snap = malloc(sizeof(*snap));
  int max = CST_PS_MAX_MODELS + 32;
  cst_ps_model_t *list = calloc((size_t)max, sizeof(*list));
  if (!snap || !list) {
    free(snap);
    free(list);
    return cst_http_send_err(c, 500, "out of memory");
  }
  if (wui_cfg_snapshot(w, snap) != 0) {
    free(snap);
    free(list);
    return cst_http_send_err(c, 409, "正在切换设置，稍后再试");
  }
  int api_rc = -1;
  char err[256] = "";
  int n = cst_ps_models(snap, rf[0] == '1', list, max, &api_rc, err,
                        sizeof(err));
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddStringToObject(o, "provider", snap->provider);
    cJSON_AddStringToObject(o, "current", snap->model);
    cJSON_AddStringToObject(o, "api_base", snap->api_base);
    cJSON_AddBoolToObject(o, "key_set", snap->api_key[0] != 0);
    cJSON_AddNumberToObject(o, "api_count", api_rc >= 0 ? api_rc : -1);
    if (api_rc == CST_MODELS_AUTH) {
      char msg[400];
      snprintf(msg, sizeof(msg), "%s 拒绝了当前 API key（%.200s），请换一个",
               snap->provider, err);
      cJSON_AddStringToObject(o, "error", msg);
      cJSON_AddBoolToObject(o, "auth", 1);
    } else if (api_rc < 0 && err[0]) {
      char msg[400];
      snprintf(msg, sizeof(msg), "拉取模型列表失败：%.300s", err);
      cJSON_AddStringToObject(o, "api_error", msg);
    }
    cJSON *arr = cJSON_AddArrayToObject(o, "models");
    for (int i = 0; arr && i < n; i++) {
      cJSON *e = cJSON_CreateObject();
      if (!e)
        continue;
      cJSON_AddStringToObject(e, "id", list[i].id);
      cJSON_AddBoolToObject(e, "api", list[i].api);
      model_info_json(e, snap->provider, list[i].id);
      cJSON_AddItemToArray(arr, e);
    }
  }
  memset(snap->api_key, 0, sizeof(snap->api_key));
  free(snap);
  free(list);
  return wui_send_obj(c, api_rc == CST_MODELS_AUTH ? 401 : 200, o);
}

/* The answer to a key check / provider switch, in the browser's words. */
static int ps_reply(wui_t *w, cst_http_conn_t *c, int r, const char *who,
                    const char *err) {
  char msg[512];
  if (r == CST_PS_UNKNOWN) {
    snprintf(msg, sizeof(msg), "没有这个提供商：%.64s", who);
    return cst_http_send_err(c, 404, msg);
  }
  if (r == CST_MODELS_AUTH) {
    snprintf(msg, sizeof(msg), "%.64s 拒绝了这个 API key（%.300s）", who, err);
    return cst_http_send_err(c, 401, msg);
  }
  if (r < 0) {
    cJSON *o = cJSON_CreateObject();
    if (o) {
      snprintf(msg, sizeof(msg), "%.64s 需要 API key", who);
      cJSON_AddStringToObject(o, "error", msg);
      cJSON_AddBoolToObject(o, "need_key", 1);
    }
    return wui_send_obj(c, 400, o);
  }
  const cst_agent_config_t *cfg = cst_agent_config(w->agent);
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "provider", cfg->provider);
    cJSON_AddStringToObject(o, "model", cfg->model);
    msg[0] = 0;
    if (r & CST_PS_UNSAVED)
      snprintf(msg, sizeof(msg), "key 没能写进 credentials 文件，只在本次运行有效");
    else if (r & CST_PS_UNVERIFIED)
      snprintf(msg, sizeof(msg), "没能验证 key（%.300s），已先保存", err);
    if (msg[0])
      cJSON_AddStringToObject(o, "warning", msg);
  }
  wui_emit_state(w);
  return wui_send_obj(c, 200, o);
}

/* Wipe a secret out of a parsed body before it is freed. */
static void wipe_str(const cJSON *s) {
  if (cJSON_IsString(s) && s->valuestring)
    memset(s->valuestring, 0, strlen(s->valuestring));
}

/* POST /api/provider {"name": "...", "key": "..."?} */
static int h_provider_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cst_agent_config_t *cfg = cst_agent_config_mut(w->agent);
  cJSON *j = wui_body(c);
  const cJSON *name = j ? cJSON_GetObjectItem(j, "name") : NULL;
  const cJSON *key = j ? cJSON_GetObjectItem(j, "key") : NULL;
  if (!cJSON_IsString(name) || (key && !cJSON_IsString(key))) {
    wipe_str(key);
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "需要 {\"name\": \"提供商\", \"key\": 可选}");
  }
  char who[64], err[256] = "";
  snprintf(who, sizeof(who), "%s", name->valuestring);
  int r = cst_ps_switch_provider(cfg, who, key ? key->valuestring : NULL, err,
                                 sizeof(err));
  wipe_str(key);
  cJSON_Delete(j);
  if (r >= 0) {
    char line[256];
    snprintf(line, sizeof(line), "提供商 → %s · 模型 %s", cfg->provider,
             cfg->model[0] ? cfg->model : "(未选)");
    wui_emit_str(w, "status", "message", line);
  }
  return ps_reply(w, c, r, who, err);
}

/* POST /api/key {"key": "..."}: replace the current provider's key. */
static int h_key_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cst_agent_config_t *cfg = cst_agent_config_mut(w->agent);
  cJSON *j = wui_body(c);
  const cJSON *key = j ? cJSON_GetObjectItem(j, "key") : NULL;
  if (!cJSON_IsString(key) || !key->valuestring[0]) {
    wipe_str(key);
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "需要 {\"key\": \"...\"}");
  }
  char err[256] = "";
  int r = cst_ps_set_key(cfg, key->valuestring, err, sizeof(err));
  wipe_str(key);
  cJSON_Delete(j);
  return ps_reply(w, c, r, cfg->provider, err);
}

static int h_undo_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  char report[2048] = "";
  if (cst_agent_undo(w->agent, report, sizeof(report)) != 0)
    return cst_http_send_err(c, 409, "nothing to undo");
  wui_emit_str(w, "status", "message", report);
  wui_emit_state(w);
  return cst_http_send_str(c, 200, "text/plain; charset=utf-8", report);
}

static int h_compact_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  char err[256] = "";
  if (cst_agent_compact(w->agent, err, sizeof(err)) != 0)
    return cst_http_send_err(c, 500, err);
  wui_emit_state(w);
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

static int h_attach_upload_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  char name[256] = "pasted.png";
  cst_http_query(req, "name", name, sizeof(name));
  if (req->body_len == 0)
    return cst_http_send_err(c, 400, "empty body");
  char err[256] = "";
  if (cst_agent_attach_bytes(w->agent, name, req->body, req->body_len, err,
                             sizeof(err)) != 0)
    return cst_http_send_err(c, 400, err[0] ? err : "cannot attach the image");
  wui_emit_state(w);
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

static int h_attach_clear_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cst_agent_pending_clear(w->agent);
  wui_emit_state(w);
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

WUI_EXCLUSIVE(h_session_new)
WUI_EXCLUSIVE(h_workspace)
WUI_EXCLUSIVE(h_session_switch)
WUI_EXCLUSIVE(h_undo)
WUI_EXCLUSIVE(h_compact)
WUI_EXCLUSIVE(h_attach_upload)
WUI_EXCLUSIVE(h_attach_clear)
WUI_EXCLUSIVE(h_provider)
WUI_EXCLUSIVE(h_key)

static int h_quit(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  w->stopping = 1;
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

/* --- auth ---------------------------------------------------------------- */

static int token_matches(const wui_t *w, const char *given) {
  if (!given || !w->token[0])
    return 0;
  size_t a = strlen(given), b = strlen(w->token);
  if (a != b)
    return 0;
  unsigned diff = 0;
  for (size_t i = 0; i < a; i++)
    diff |= (unsigned char)given[i] ^ (unsigned char)w->token[i];
  return diff == 0;
}

static int cookie_token(const char *cookie, char *out, size_t out_sz) {
  const char *p = cookie;
  while (p && *p) {
    while (*p == ' ' || *p == ';')
      p++;
    if (strncmp(p, "cst_token=", 10) == 0) {
      const char *v = p + 10;
      const char *end = strchr(v, ';');
      size_t n = end ? (size_t)(end - v) : strlen(v);
      if (n >= out_sz)
        n = out_sz - 1;
      memcpy(out, v, n);
      out[n] = 0;
      return 0;
    }
    p = strchr(p, ';');
  }
  return -1;
}

/* Host header must name this machine's loopback when no token is required:
 * a DNS-rebinding page would send its own name here. */
static int host_is_loopback(const char *host) {
  if (!host || !host[0])
    return 0;
  while (*host == ' ')
    host++;
  if (strncmp(host, "127.0.0.1", 9) == 0) {
    char next = host[9];
    return next == 0 || next == ':';
  }
  if (strncmp(host, "localhost", 9) == 0) {
    char next = host[9];
    return next == 0 || next == ':';
  }
  if (strncmp(host, "[::1]", 5) == 0) {
    char next = host[5];
    return next == 0 || next == ':';
  }
  return 0;
}

static int strncasecmp_ascii(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    char x = a[i], y = b[i];
    if (x >= 'A' && x <= 'Z')
      x = (char)(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z')
      y = (char)(y - 'A' + 'a');
    if (x != y)
      return x < y ? -1 : 1;
    if (!x)
      return 0;
  }
  return 0;
}

/* A browser names the page that sent a request in Origin. Without a token
 * that is the only thing that tells our own page from any site the user
 * visits: a no-cors POST with a text/plain body needs no preflight and
 * carries Host: 127.0.0.1. So it must be this very origin. */
static int origin_is_self(const char *origin, const char *host) {
  if (!origin)
    return 1; /* curl and friends; browsers always send it on POST */
  while (*origin == ' ')
    origin++;
  const char *rest = NULL;
  if (strncmp(origin, "http://", 7) == 0)
    rest = origin + 7;
  else if (strncmp(origin, "https://", 8) == 0)
    rest = origin + 8;
  if (!rest || !host)
    return 0;
  while (*host == ' ')
    host++;
  size_t n = strlen(host);
  while (n && (host[n - 1] == ' ' || host[n - 1] == '\t'))
    n--;
  return strlen(rest) == n && strncasecmp_ascii(rest, host, n) == 0;
}

static int wui_auth(const cst_http_req_t *req, void *ud) {
  wui_t *w = ud;
  if (!w->need_auth)
    return host_is_loopback(req->host) && origin_is_self(req->origin, req->host)
               ? 0
               : -1;
  char buf[128];
  if (req->authorization && strncmp(req->authorization, "Bearer ", 7) == 0 &&
      token_matches(w, req->authorization + 7))
    return 0;
  if (req->cookie && cookie_token(req->cookie, buf, sizeof(buf)) == 0 &&
      token_matches(w, buf))
    return 0;
  if (cst_http_query(req, "token", buf, sizeof(buf)) == 0 &&
      token_matches(w, buf))
    return 0;
  return -1;
}

/* --- startup ------------------------------------------------------------- */

static volatile sig_atomic_t g_webui_stop;

static void webui_on_signal(int sig) {
  (void)sig;
  g_webui_stop = 1;
}

static void wui_make_token(char *out, size_t out_sz) {
  unsigned char raw[16];
  size_t got = 0;
  FILE *fp = fopen("/dev/urandom", "rb");
  if (fp) {
    got = fread(raw, 1, sizeof(raw), fp);
    fclose(fp);
  }
  if (got != sizeof(raw)) {
    unsigned seed = (unsigned)(os_now_ms() * 1000.0) ^ (unsigned)os_getpid();
    for (size_t i = 0; i < sizeof(raw); i++) {
      seed = seed * 1103515245u + 12345u;
      raw[i] = (unsigned char)(seed >> 16);
    }
  }
  static const char hex[] = "0123456789abcdef";
  size_t o = 0;
  for (size_t i = 0; i < sizeof(raw) && o + 2 < out_sz; i++) {
    out[o++] = hex[raw[i] >> 4];
    out[o++] = hex[raw[i] & 15];
  }
  out[o] = 0;
}

static void open_browser(const char *url) {
  char cmd[600];
#if defined(_WIN32)
  snprintf(cmd, sizeof(cmd), "start \"\" \"%s\"", url);
#elif defined(__APPLE__)
  snprintf(cmd, sizeof(cmd), "open '%s'", url);
#else
  /* Termux has no xdg-open; termux-open-url hands the URL to Android. */
  const char *opener =
      getenv("TERMUX_VERSION") ? "termux-open-url" : "xdg-open";
  snprintf(cmd, sizeof(cmd), "%s '%s' >/dev/null 2>&1 &", opener, url);
#endif
  os_run_result_t r;
  memset(&r, 0, sizeof(r)); /* a NULL result makes the runner refuse */
  os_run_shell_c(".", cmd, 0, &r);
  os_run_result_free(&r);
}

int cst_webui_run(cst_agent_t *agent, const cst_webui_opts_t *opts) {
  cst_webui_opts_t def;
  if (!opts) {
    memset(&def, 0, sizeof(def));
    opts = &def;
  }
  wui_t *w = calloc(1, sizeof(*w));
  if (!w)
    return 1;
  pthread_mutex_init(&w->mu, NULL);
  w->agent = agent;
  w->perm_timeout_s = opts->perm_timeout_s;
  w->root = opts->root;
  pthread_cond_init(&w->cv, NULL);
  snprintf(w->host, sizeof(w->host), "%s",
           opts->host && opts->host[0] ? opts->host : "127.0.0.1");
  if (opts->token && opts->token[0]) {
    if (strlen(opts->token) >= sizeof(w->token)) {
      fprintf(stderr, "webui: the token is longer than %d characters\n",
              (int)sizeof(w->token) - 1);
      pthread_cond_destroy(&w->cv);
      pthread_mutex_destroy(&w->mu);
      free(w);
      return 1;
    }
    snprintf(w->token, sizeof(w->token), "%s", opts->token);
    w->need_auth = 1;
  } else if (strcmp(w->host, "127.0.0.1") != 0 &&
             strcmp(w->host, "localhost") != 0 && strcmp(w->host, "::1") != 0) {
    wui_make_token(w->token, sizeof(w->token));
    w->need_auth = 1;
  }

  static cst_http_route_t routes[] = {
      {"GET", "/", h_asset, NULL, 0, 0},
      {"GET", "/api/state", h_state, NULL, 0, 0},
      {"GET", "/api/session", h_session, NULL, 0, 0},
      {"GET", "/api/events", h_events, NULL, 0, 0},
      {"GET", "/api/sessions", h_sessions, NULL, 0, 0},
      {"POST", "/api/sessions/new", h_session_new, NULL, 0, 0},
      {"POST", "/api/sessions/switch", h_session_switch, NULL, 0, 0},
      {"POST", "/api/workspace", h_workspace, NULL, 0, 0},
      {"POST", "/api/turn", h_turn, NULL, 0, 0},
      {"POST", "/api/cancel", h_cancel, NULL, 0, 0},
      {"POST", "/api/permission", h_permission, NULL, 0, 0},
      {"POST", "/api/ask_user", h_ask_user, NULL, 0, 0},
      {"POST", "/api/config", h_config, NULL, 0, 0},
      {"GET", "/api/providers", h_providers, NULL, 0, 0},
      {"GET", "/api/models", h_models, NULL, 0, 0},
      {"POST", "/api/provider", h_provider, NULL, 0, 0},
      {"POST", "/api/key", h_key, NULL, 0, 0},
      {"POST", "/api/undo", h_undo, NULL, 0, 0},
      {"POST", "/api/compact", h_compact, NULL, 0, 0},
      {"POST", "/api/attach", h_attach_upload, NULL, 0, 32u * 1024u * 1024u},
      {"DELETE", "/api/attach", h_attach_clear, NULL, 0, 0},
      {"POST", "/api/quit", h_quit, NULL, 0, 0},
      {"GET", "*", h_asset, NULL, 0, 0},
  };
  for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
    routes[i].ud = w;
    routes[i].auth = w->need_auth || strcmp(routes[i].path, "/") != 0;
  }
  /* the shell page and its assets carry no token (app.js reads it from the
   * URL and sets the cookie); h_asset checks /api/attach/ itself */
  routes[0].auth = 0;
  routes[sizeof(routes) / sizeof(routes[0]) - 1].auth = 0;

  cst_http_opts_t ho;
  memset(&ho, 0, sizeof(ho));
  ho.host = w->host;
  ho.port = opts->port;
  ho.max_body = 1024 * 1024;
  ho.max_conn = 32;
  ho.routes = routes;
  ho.nroutes = (int)(sizeof(routes) / sizeof(routes[0]));
  ho.auth = wui_auth;
  ho.auth_ud = w;
  char err[256] = "";
  w->srv = cst_http_start(&ho, err, sizeof(err));
  if (!w->srv) {
    fprintf(stderr, "webui: cannot listen on %s:%d: %s\n", w->host,
            opts->port, err);
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->mu);
    free(w);
    return 1;
  }
  char url[256];
  snprintf(url, sizeof(url), "http://%s:%d/%s", strcmp(w->host, "0.0.0.0") == 0
                                                   ? "127.0.0.1"
                                                   : w->host,
           cst_http_port(w->srv),
           w->need_auth ? "" : "");
  fprintf(stderr, "webui: %s\n", url);
  if (w->need_auth)
    fprintf(stderr, "webui: token %s  (append #token=%s to the URL)\n", w->token,
            w->token);
  fflush(stderr);
  wui_emit_state(w);
  if (opts->open_browser) {
    char full[sizeof(url) + 80];
    snprintf(full, sizeof(full), "%s%s%s", url, w->need_auth ? "#token=" : "",
             w->need_auth ? w->token : "");
    open_browser(full);
  }

  if (opts->prompt && opts->prompt[0]) {
    char err2[256] = "";
    if (wui_start_turn(w, opts->prompt, err2, sizeof(err2)) != 0)
      fprintf(stderr, "webui: %s\n", err2);
  }

  /* Serve until Ctrl+C, /api/quit or a signal. */
  signal(SIGINT, webui_on_signal);
  signal(SIGTERM, webui_on_signal);
  while (!w->stopping && !g_webui_stop) {
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 200 * 1000 * 1000;
    nanosleep(&ts, NULL);
  }
  fprintf(stderr, "webui: shutting down\n");
  /* Wake a turn parked on a permission/ask_user answer, cancel it and wait
   * for its thread: it emits through w, and the agent is destroyed next. */
  pthread_mutex_lock(&w->mu);
  w->stopping = 1;
  pthread_cond_broadcast(&w->cv);
  int live = w->turn_live;
  pthread_mutex_unlock(&w->mu);
  cst_agent_request_cancel(w->agent); /* also a /api/compact in flight */
  if (live) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 30;
    pthread_mutex_lock(&w->mu);
    while (w->turn_live &&
           pthread_cond_timedwait(&w->cv, &w->mu, &deadline) == 0)
      ;
    live = w->turn_live;
    pthread_mutex_unlock(&w->mu);
  }
  if (live) {
    /* still running (a command ignoring cancel): the caller would destroy
     * the agent under it, so leave without tearing anything down */
    fprintf(stderr, "webui: the running turn did not stop in 30 s\n");
    fflush(NULL);
    _Exit(1);
  }
  if (cst_http_stop(w->srv) > 0) {
    /* a handler still runs and uses w and the agent: same as above */
    fprintf(stderr, "webui: a request did not finish in 30 s\n");
    fflush(NULL);
    _Exit(1);
  }
  cst_http_free(w->srv);
  for (int i = 0; i < WUI_RING; i++)
    free(w->ring[i].frame);
  if (w->md)
    cst_web_md_free(w->md);
  pthread_cond_destroy(&w->cv);
  pthread_mutex_destroy(&w->mu);
  free(w);
  return 0;
}
