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
#include "cst_ext.h"
#include "cst_http.h"
#include "cst_mcp.h"
#include "cst_forge.h"
#include "cst_models.h"
#include "cst_perms.h"
#include "cst_modes.h"
#include "cst_pkg.h"
#include "cst_plugins.h"
#include "cst_provider_switch.h"
#include "cst_sandbox.h"
#include "cst_side_ask.h"
#include "cst_skills.h"
#include "cst_subagent.h"
#include "cst_runtime.h"
#include "cst_update.h"
#include "cst_worktree.h"
#include "cst_tools.h"
#include "cst_trajectory.h"
#include "cst_util.h"
#include "cst_version.h"
#include "cst_web_md.h"
#include "cst_webui.h"
#include "cst_pty.h"
#include "cJSON.h"
#include "mm_tool.h"
#include "os_compat.h"

#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WUI_RING 2000
#define WUI_TOOL_OUT 32768
/* Sent to a client whose cursor fell out of the ring. The transcript can only
 * be rebuilt from a snapshot, so the client re-fetches /api/session and drops
 * the events it has seen up to the snapshot's seq. */
#define WUI_RESYNC_FRAME \
  "event: resync\ndata: {\"type\":\"resync\",\"reason\":\"lag\"}\n\n"
#define WUI_ASK_MAX 1024

typedef struct {
  const char *name;
  const char *ctype;
  const unsigned char *data;
  size_t len;
} wui_asset_t;

#include "web_assets.inc"

/* The public handle (include/cst_webui.h) is the same object: one type, so
 * the embedded API needs no cast at every call. */
typedef struct cst_webui_ctx wui_t;

typedef struct wui_sse {
  struct cst_webui_ctx *w;
  cst_http_conn_t *c;
  uint64_t cursor;
  int resync; /* the gap could not be replayed: start from a snapshot */
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int closed;
  struct wui_sse *next;
} wui_sse_t;

typedef struct cst_webui_ctx {
  cst_agent_t *agent;
  cst_http_server_t *srv;
  char host[64];
  char token[64];
  int need_auth;
  const char *root; /* --web-dev: serve assets from disk */
  int perm_timeout_s;
  int show_thinking; /* settings.json: reasoning starts expanded */
  char forge_shell[OS_PATH_MAX]; /* "" = probe for a template */
  char forge_root[1024];        /* "" = ~/.hermit/forge */
  /* The last release check and when it ran (ms). One tap of "check for
   * updates" that arrives twice must not mean two requests. */
  cst_update_t upd;
  double upd_at;
  /* Guards upd/upd_at on its own, not w->mu: the check blocks on the network
   * for up to 15 s and w->mu is what the turn thread takes to emit events. */
  pthread_mutex_t upd_mu;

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
  uint64_t run_id; /* increments at every accepted main turn */
  int cur_turn, cur_step;
  double turn_started_ms;
  struct {
    char id[CTL_MAX_ID];
    double started_ms;
  } tool_times[64];
  uint64_t req_id; /* permission/ask id counter */
  uint64_t perm_id;
  int perm_active, perm_answer;
  uint64_t ask_id;
  int ask_active, ask_rc; /* ask_rc: 0 pending, 1 answered, -1 dismissed */
  /* Snapshot for a client that arrives mid-turn or mid-question. The session
   * only gets a message when its step ends, so the answer still streaming
   * lives here; the open question likewise, because a fresh client starts at
   * the head of the ring and would never see that event. */
  cst_buf_t live_html;
  int live_msgs; /* session length the live tail started at */
  char *turn_prompt; /* this turn's user text, already on screen */
  char *pending_json;
  uint64_t pending_seq; /* event of the open permission/ask_user, 0 = none */
  char ask_ans[WUI_ASK_MAX];

  /* turn thread only: the tail of a UTF-8 sequence split across deltas,
   * [0] think_delta, [1] assistant_delta */
  cst_utf8_hold_t carry[2];

  /* Side ask (旁问): shared kernel handle; independent of w->busy. */
  cst_side_ask_t *side_ask;

  /* Job output coalescing (runtime hook thread only, guarded by job_mu). */
  pthread_mutex_t job_mu;
  struct {
    char id[32];
    int used;
    cst_buf_t raw;
    unsigned long start;
    double last_ms;
  } job_bufs[32];

  volatile int stopping;
} wui_t;

static void wui_side_ask_discard(wui_t *w, const char *reason);
static void wui_emit_state(wui_t *w);
static void wui_job_event(const char *type, const char *json, void *ud);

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

/* An open question is remembered twice: as its own event payload (a client
 * that only reads the stream is pointed back at it, see h_events) and as the
 * snapshot's `pending`, so a page that loads mid-question can answer it
 * without depending on a replay. */
static uint64_t wui_emit_pending(wui_t *w, const char *type, cJSON *o) {
  /* The snapshot copy gets the same `type`/`seq` the event carries, so a page
   * can feed it to the same handler as a streamed question. */
  cJSON *copy = o ? cJSON_Duplicate(o, 1) : NULL;
  uint64_t seq = wui_emit(w, type, o);
  if (copy) {
    cJSON_AddStringToObject(copy, "type", type);
    cJSON_AddNumberToObject(copy, "seq", (double)seq);
  }
  char *js = copy ? cJSON_PrintUnformatted(copy) : NULL;
  cJSON_Delete(copy);
  pthread_mutex_lock(&w->mu);
  free(w->pending_json);
  w->pending_json = js;
  w->pending_seq = seq;
  pthread_mutex_unlock(&w->mu);
  return seq;
}

static void wui_clear_pending_locked(wui_t *w) {
  free(w->pending_json);
  w->pending_json = NULL;
  w->pending_seq = 0;
}

/* Prose that is still streaming, for the snapshot. `live_html` holds the
 * assistant's HTML, `live_msgs` the session length it started at: a step that
 * ended committed its message, and the same text would then appear twice
 * (once from the history, once from this tail). */
static void wui_live_reset(wui_t *w) {
  pthread_mutex_lock(&w->mu);
  w->live_html.len = 0;
  w->live_msgs = cst_session_count(cst_agent_session(w->agent));
  pthread_mutex_unlock(&w->mu);
}

/* Trajectory anchors shared by every event of the running turn. */
static void wui_run_meta(wui_t *w, cJSON *o) {
  if (!w || !o)
    return;
  double now = os_wall_ms();
  pthread_mutex_lock(&w->mu);
  uint64_t run = w->run_id;
  int turn = w->cur_turn;
  int step = w->cur_step;
  pthread_mutex_unlock(&w->mu);
  if (run)
    cJSON_AddNumberToObject(o, "run_id", (double)run);
  cJSON_AddNumberToObject(o, "turn", turn);
  cJSON_AddNumberToObject(o, "step", step);
  cJSON_AddNumberToObject(o, "ts", now);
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
  wui_run_meta(w, o);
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
  /* The running engine's own version. The page shows it in the settings sheet
   * and uses it to answer "is there an update", so it has to be the version
   * the C side was compiled with, not something baked into the JS. */
  cJSON_AddStringToObject(o, "version", CST_VERSION);
  cJSON_AddStringToObject(o, "platform", cst_platform_name());
  {
    static const char *const caps[] = {
        "assistant_delta", "think_delta", "assistant_html", "status", "tool",
        "tool_result",     "todo",        "permission",     "ask_user",
        "state",           "turn_begin",  "turn_end",       "error",
        "step",            "trajectory",  "tool_schema",
        "session",         "resync",      "pty_out",        "pty_exit",
        "job_queued",      "job_started", "job_output",     "job_finished",
        "pty_attach",
        "side_ask_turn_begin", "side_ask_delta", "side_ask_think_delta",
        "side_ask_tool", "side_ask_turn_end", "side_ask_discarded"};
    cJSON *cap = cJSON_AddArrayToObject(o, "capabilities");
    for (size_t i = 0; cap && i < sizeof(caps) / sizeof(caps[0]); i++)
      cJSON_AddItemToArray(cap, cJSON_CreateString(caps[i]));
  }
  cJSON_AddNumberToObject(o, "pty_sessions", cst_pty_count());
  cJSON_AddStringToObject(o, "workspace", cfg->workspace_root);
  cJSON_AddStringToObject(o, "session", sid);
  cJSON_AddStringToObject(o, "provider", cfg->provider);
  cJSON_AddStringToObject(o, "model", cfg->model);
  cJSON_AddStringToObject(o, "effort", cfg->effort);
  cJSON_AddStringToObject(o, "mode", cst_mode_name(cfg->mode));
  cJSON_AddStringToObject(o, "approval", cst_approval_name(cfg->approval));
  cJSON_AddStringToObject(o, "protocol_tools", cst_protocol_name(cfg->protocol));
  cJSON_AddBoolToObject(o, "plan_mode", cfg->plan_mode);
  cJSON_AddBoolToObject(o, "show_thinking", w->show_thinking);
  cJSON_AddBoolToObject(o, "status_busy", w->busy);
  cJSON_AddNumberToObject(o, "run_id", (double)w->run_id);
  {
    cJSON *sa = cJSON_AddObjectToObject(o, "side_ask");
    /* Snapshot without w->mu: wui_emit already takes mu, and state may be
     * built from emit_state — locking here would deadlock. */
    cst_side_ask_t *ask = w->side_ask;
    if (sa && ask && cst_side_ask_id(ask)[0]) {
      cJSON_AddStringToObject(sa, "id", cst_side_ask_id(ask));
      cJSON_AddBoolToObject(sa, "busy", cst_side_ask_busy(ask) != 0);
      const char *ans = cst_side_ask_answer(ask);
      cJSON_AddBoolToObject(sa, "has_answer", ans && ans[0]);
    } else if (sa) {
      cJSON_AddNullToObject(sa, "id");
      cJSON_AddBoolToObject(sa, "busy", 0);
      cJSON_AddBoolToObject(sa, "has_answer", 0);
    }
  }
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
  const int key_set = key_source(cfg, cfg->provider, from, sizeof(from));
  cJSON_AddBoolToObject(o, "key_set", key_set);
  cJSON_AddBoolToObject(o, "need_key", !key_set);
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
  /* Honest sandbox readout for the chrome gauges (same shape as /api/settings). */
  {
    int sk = cst_sandbox_probe();
    cJSON *sb = cJSON_AddObjectToObject(o, "sandbox");
    if (sb) {
      cJSON_AddStringToObject(sb, "kind", cst_sandbox_name(sk));
      cJSON_AddBoolToObject(sb, "active", sk != CST_SANDBOX_NONE);
      char *l = cst_sandbox_labels();
      if (l)
        cJSON_AddStringToObject(sb, "labels", l);
      free(l);
    }
  }
  /* Each pending image keeps the shape it always had (a human line the TUI
   * also prints) and gains `rel`, the stored name a front end needs to show
   * the thumbnail before the message is sent. Keeping the string form is what
   * lets the TUI and the page read the same field. */
  cJSON *imgs = cJSON_AddArrayToObject(o, "pending_images");
  int n = cst_agent_pending_count(w->agent);
  for (int i = 0; i < n && imgs; i++) {
    char line[160];
    if (cst_agent_pending_describe(w->agent, i, line, sizeof(line)) != 0)
      continue;
    const char *rel = cst_agent_pending_rel(w->agent, i);
    if (!rel || !rel[0]) {
      cJSON_AddItemToArray(imgs, cJSON_CreateString(line));
      continue;
    }
    cJSON *one = cJSON_CreateObject();
    if (!one)
      continue;
    cJSON_AddStringToObject(one, "label", line);
    cJSON_AddStringToObject(one, "rel", rel);
    cJSON_AddItemToArray(imgs, one);
  }
  return o;
}

static void wui_emit_state(wui_t *w) {
  cJSON *o = wui_state_new(w);
  if (o)
    wui_emit(w, "state", o);
}

/* --- session -------------------------------------------------------------- */

static cJSON *call_json(const ctl_tool_call_t *call);

/* A text-protocol reply keeps its call frames in content: the page gets the
 * prose and the calls apart. */
typedef struct {
  cst_buf_t text;
  cJSON *calls;
  int bad;
} wui_split_t;

static void split_ev(const ctl_event_t *ev, void *ud) {
  wui_split_t *s = ud;
  if (ev->type == CTL_EV_TEXT)
    cst_buf_append(&s->text, ev->text, ev->text_len);
  else if (ev->type == CTL_EV_CALL_READY && ev->call)
    cJSON_AddItemToArray(s->calls, call_json(ev->call));
  else if (ev->type == CTL_EV_ERROR)
    s->bad = 1;
}

static int msg_protocol(const cst_message_t *m, cst_protocol_t *p) {
  cJSON *o = m->meta_json ? cJSON_Parse(m->meta_json) : NULL;
  const cJSON *pr = cJSON_GetObjectItemCaseSensitive(o, "protocol");
  int rc = cJSON_IsString(pr) ? cst_protocol_parse(pr->valuestring, p) : -1;
  cJSON_Delete(o);
  return rc;
}

/* Visible text (malloc'd) and calls of a text-protocol reply; NULL when the
 * frames do not parse, and the raw text is shown as it is. */
static char *split_reply(const char *s, cst_protocol_t p, cJSON **calls) {
  wui_split_t sp;
  memset(&sp, 0, sizeof(sp));
  sp.calls = cJSON_CreateArray();
  if (!sp.calls)
    return NULL;
  size_t n = strlen(s);
  if (p == CST_PROTO_XML) {
    mm_scan_t *sc = mm_scan_create(split_ev, &sp);
    sp.bad = !sc;
    if (sc) {
      mm_scan_feed(sc, s, n);
      mm_scan_finish(sc);
      mm_scan_destroy(sc);
    }
  } else {
    ctl_parser_t *cp = ctl_parser_create(split_ev, &sp);
    sp.bad = !cp;
    if (cp) {
      ctl_parser_feed(cp, s, n);
      ctl_parser_finish(cp);
      ctl_parser_destroy(cp);
    }
  }
  if (sp.bad || !cJSON_GetArraySize(sp.calls)) {
    cst_buf_free(&sp.text);
    cJSON_Delete(sp.calls);
    return NULL;
  }
  *calls = sp.calls;
  char *t = cst_buf_steal(&sp.text);
  return t ? t : strdup("");
}

/* Native tool_calls as [{id, name, args}], args parsed when they are JSON. */
static cJSON *native_calls(const char *tool_calls_json) {
  cJSON *in = cJSON_Parse(tool_calls_json);
  cJSON *out = cJSON_IsArray(in) ? cJSON_CreateArray() : NULL;
  const cJSON *src = out ? in : NULL;
  const cJSON *it;
  cJSON_ArrayForEach(it, src) {
    const cJSON *fn = cJSON_GetObjectItemCaseSensitive(it, "function");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
    const cJSON *nm = cJSON_GetObjectItemCaseSensitive(fn, "name");
    const cJSON *ar = cJSON_GetObjectItemCaseSensitive(fn, "arguments");
    cJSON *o = cJSON_CreateObject();
    if (!o)
      continue;
    cJSON_AddStringToObject(o, "id", cJSON_IsString(id) ? id->valuestring : "");
    cJSON_AddStringToObject(o, "name", cJSON_IsString(nm) ? nm->valuestring : "");
    cJSON *args = cJSON_IsString(ar) ? cJSON_Parse(ar->valuestring) : NULL;
    if (cJSON_IsObject(args))
      cJSON_AddItemToObject(o, "args", args);
    else {
      cJSON_Delete(args);
      cJSON_AddItemToObject(o, "args", cJSON_CreateObject());
    }
    cJSON_AddItemToArray(out, o);
  }
  cJSON_Delete(in);
  return out;
}

/* Body and exit code of a stored tool result: "[tool NAME id=ID exit=N]\n"
 * (native) or "result ID exit=N LEN\n...\nend" (text protocols). */
static void tool_out_view(const char *s, const char **body, size_t *len,
                          int *exit_code) {
  size_t n = strlen(s);
  *exit_code = 0;
  int framed = strncmp(s, "result ", 7) == 0;
  if (framed || strncmp(s, "[tool ", 6) == 0) {
    const char *nl = strchr(s, '\n');
    const char *ex = strstr(s, " exit=");
    if (ex && (!nl || ex < nl))
      *exit_code = atoi(ex + 6);
    if (nl) {
      n -= (size_t)(nl + 1 - s);
      s = nl + 1;
    } else {
      n = 0;
    }
    if (framed && n >= 4 && strcmp(s + n - 4, "\nend") == 0)
      n -= 4;
    else if (framed && n == 3 && strcmp(s, "end") == 0)
      n = 0;
  }
  *body = s;
  *len = n;
}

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
  cJSON *calls = NULL;
  char *prose = NULL;
  cst_protocol_t proto;
  if (m->role == CST_ROLE_ASSISTANT && m->tool_calls_json &&
      m->tool_calls_json[0])
    calls = native_calls(m->tool_calls_json);
  else if (m->role == CST_ROLE_ASSISTANT && m->content && m->content[0] &&
           msg_protocol(m, &proto) == 0 && cst_protocol_is_text(proto))
    prose = split_reply(m->content, proto, &calls);
  if (prose)
    cJSON_AddStringToObject(o, "text", prose);
  if (calls)
    cJSON_AddItemToObject(o, "calls", calls);
  const char *shown = prose ? prose : m->content;
  if (m->role == CST_ROLE_ASSISTANT && shown && shown[0]) {
    char *html = cst_web_md_html(shown, strlen(shown));
    if (html) {
      cJSON_AddStringToObject(o, "html", html);
      free(html);
    }
  }
  free(prose);
  if (cst_message_is_tool_result(m)) {
    const char *body;
    size_t blen;
    int ex;
    tool_out_view(m->content ? m->content : "", &body, &blen, &ex);
    size_t cap = blen > 32 * 1024 ? cst_utf8_floor(body, 32 * 1024) : blen;
    char *out = malloc(cap + 1);
    if (out) {
      memcpy(out, body, cap);
      out[cap] = 0;
      cJSON_AddStringToObject(o, "out", out);
      free(out);
    }
    cJSON_AddBoolToObject(o, "truncated", cap < blen);
    cJSON_AddNumberToObject(o, "exit", ex);
  }
  if (m->reasoning && m->reasoning[0])
    cJSON_AddStringToObject(o, "reasoning", m->reasoning);
  if (cst_message_is_note(m))
    cJSON_AddBoolToObject(o, "note", 1);
  if (cst_message_is_tool_result(m))
    cJSON_AddBoolToObject(o, "tool_result", 1);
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
  /* A snapshot and the events after it have to meet exactly once: the seq is
   * read before the messages, so a client that resumes at seq+1 can only miss
   * state that this snapshot does not have yet (it then applies that event
   * twice at worst, never zero times). `live` is the answer still streaming
   * (the session only gets it when its step ends) and `pending` is the
   * permission/ask_user a freshly opened page must still be able to answer. */
  pthread_mutex_lock(&w->mu);
  uint64_t seq = w->seq;
  int busy = w->busy;
  int live_msgs = w->live_msgs;
  char *prompt = w->turn_prompt ? strdup(w->turn_prompt) : NULL;
  char *live = w->live_html.len ? strdup(w->live_html.buf) : NULL;
  char *pending_json = w->pending_json ? strdup(w->pending_json) : NULL;
  pthread_mutex_unlock(&w->mu);

  cJSON *root = cJSON_CreateObject();
  if (!root) {
    free(prompt);
    free(live);
    free(pending_json);
    return NULL;
  }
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

  char sid[128] = "";
  cst_agent_session_id(w->agent, sid, sizeof(sid));
  cJSON_AddStringToObject(root, "session", sid);
  cJSON_AddNumberToObject(root, "seq", (double)seq);
  cJSON_AddBoolToObject(root, "busy", busy);
  pthread_mutex_lock(&w->mu);
  cJSON_AddNumberToObject(root, "run_id", (double)w->run_id);
  pthread_mutex_unlock(&w->mu);
  /* The step's message was committed after all: the history has it. */
  if (live && n != live_msgs)
    live[0] = 0;
  if (busy && (live || prompt)) {
    cJSON *lv = cJSON_AddObjectToObject(root, "live");
    if (lv) {
      if (live && live[0])
        cJSON_AddStringToObject(lv, "html", live);
      if (prompt)
        cJSON_AddStringToObject(lv, "prompt", prompt);
    }
  }
  free(prompt);
  free(live);
  if (pending_json) {
    cJSON *pj = cJSON_Parse(pending_json);
    if (pj)
      cJSON_AddItemToObject(root, "pending", pj);
    free(pending_json);
  }
  char *out = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return out;
}

/* --- hooks --------------------------------------------------------------- */

static int wui_md_emit(const char *html, size_t len, void *ud) {
  wui_t *w = ud;
  if (len) {
    /* Kept for the snapshot: a page that loads in the middle of this answer
     * rebuilds the bubble from here instead of starting mid-paragraph. Only
     * the current step's prose, though -- once the session grew, the text is
     * committed and a tail on top of it would repeat it. */
    int n = cst_session_count(cst_agent_session(w->agent));
    pthread_mutex_lock(&w->mu);
    if (n != w->live_msgs) {
      w->live_html.len = 0;
      w->live_msgs = n;
    }
    cst_buf_append(&w->live_html, html, len);
    pthread_mutex_unlock(&w->mu);
    wui_emit_text(w, "assistant_html", html, len);
  }
  return 0;
}

static void on_status(const char *msg, void *ud) {
  wui_emit_str((wui_t *)ud, "status", "message", msg);
}

static void on_turn_begin(const char *user_text, void *ud) {
  wui_t *w = ud;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return;
  /* The engine announces the turn before it appends the message, so the
   * snapshot carries the prompt: a page that opens in between would otherwise
   * show an answer without its question. */
  char *p = strdup(user_text ? user_text : "");
  pthread_mutex_lock(&w->mu);
  free(w->turn_prompt);
  w->turn_prompt = p;
  w->live_html.len = 0;
  w->live_msgs = cst_session_count(cst_agent_session(w->agent));
  w->cur_turn = cst_agent_current_turn(w->agent) + 1;
  w->cur_step = 0;
  w->turn_started_ms = os_now_ms();
  pthread_mutex_unlock(&w->mu);
  cJSON_AddStringToObject(o, "text", user_text ? user_text : "");
  wui_run_meta(w, o);
  wui_emit(w, "turn_begin", o);
}

static void on_turn_end_hook(int rc, const char *err, void *ud) {
  wui_t *w = ud;
  /* Flush markdown outside the emit path used below. */
  pthread_mutex_lock(&w->mu);
  cst_web_md_t *md = w->md;
  w->md = NULL;
  w->busy = 0;
  pthread_mutex_unlock(&w->mu);
  if (md) {
    cst_web_md_finish(md);
    cst_web_md_free(md);
  }
  wui_live_reset(w);
  double dur_ms = 0;
  pthread_mutex_lock(&w->mu);
  free(w->turn_prompt);
  w->turn_prompt = NULL;
  if (w->turn_started_ms > 0)
    dur_ms = os_now_ms() - w->turn_started_ms;
  pthread_mutex_unlock(&w->mu);
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddNumberToObject(o, "rc", rc);
    cJSON_AddStringToObject(o, "error", err ? err : "");
    cJSON_AddNumberToObject(o, "duration_ms", dur_ms > 0 ? dur_ms : 0);
    wui_run_meta(w, o);
    wui_emit(w, "turn_end", o);
  }
  wui_emit_state(w);
}

static void on_error_hook(const char *kind, const char *message, void *ud) {
  wui_t *w = ud;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return;
  cJSON_AddStringToObject(o, "kind", kind ? kind : "");
  cJSON_AddStringToObject(o, "message", message ? message : "");
  wui_run_meta(w, o);
  wui_emit(w, "error", o);
}

static void on_step_begin_hook(int turn, int step, void *ud) {
  wui_t *w = ud;
  pthread_mutex_lock(&w->mu);
  w->cur_turn = turn;
  w->cur_step = step;
  pthread_mutex_unlock(&w->mu);
}

static void on_step_hook(const cst_step_info_t *info, void *ud) {
  wui_t *w = ud;
  if (!info)
    return;
  pthread_mutex_lock(&w->mu);
  w->cur_turn = info->turn;
  w->cur_step = info->step;
  pthread_mutex_unlock(&w->mu);
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return;
  cJSON_AddNumberToObject(o, "started_at", info->started_at);
  cJSON_AddNumberToObject(o, "ended_at", info->ended_at);
  cJSON_AddNumberToObject(o, "duration_ms", info->duration_ms);
  if (info->ttft_ms >= 0)
    cJSON_AddNumberToObject(o, "ttft_ms", info->ttft_ms);
  else
    cJSON_AddNullToObject(o, "ttft_ms");
  cJSON_AddStringToObject(o, "model", info->model ? info->model : "");
  cJSON_AddStringToObject(o, "protocol", info->protocol ? info->protocol : "");
  cJSON_AddBoolToObject(o, "ok", info->ok);
  cJSON_AddStringToObject(o, "finish_reason",
                          info->finish_reason ? info->finish_reason : "");
  if (info->error)
    cJSON_AddStringToObject(o, "error", info->error);
  cJSON *u = cJSON_AddObjectToObject(o, "usage");
  if (u) {
    cJSON_AddNumberToObject(u, "prompt", (double)info->prompt_tokens);
    cJSON_AddNumberToObject(u, "completion", (double)info->completion_tokens);
    cJSON_AddNumberToObject(u, "cached", (double)info->cached_tokens);
    cJSON_AddNumberToObject(u, "cache_miss", (double)info->cache_miss_tokens);
    cJSON_AddNumberToObject(u, "reasoning", (double)info->reasoning_tokens);
    if (info->has_cost)
      cJSON_AddNumberToObject(u, "cost", info->cost);
    else
      cJSON_AddNullToObject(u, "cost");
  }
  wui_run_meta(w, o);
  wui_emit(w, "step", o);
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
  if (call && call->id[0] && phase && strcmp(phase, "run") == 0) {
    pthread_mutex_lock(&w->mu);
    int slot = -1;
    for (int i = 0; i < 64; i++) {
      if (!w->tool_times[i].id[0]) {
        if (slot < 0)
          slot = i;
        continue;
      }
      if (strcmp(w->tool_times[i].id, call->id) == 0) {
        slot = i;
        break;
      }
    }
    if (slot >= 0) {
      snprintf(w->tool_times[slot].id, sizeof(w->tool_times[slot].id), "%s",
               call->id);
      w->tool_times[slot].started_ms = os_now_ms();
    }
    pthread_mutex_unlock(&w->mu);
  }
  wui_run_meta(w, o);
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
  double dur = -1;
  if (call && call->id[0]) {
    pthread_mutex_lock(&w->mu);
    for (int i = 0; i < 64; i++) {
      if (w->tool_times[i].id[0] &&
          strcmp(w->tool_times[i].id, call->id) == 0) {
        dur = os_now_ms() - w->tool_times[i].started_ms;
        w->tool_times[i].id[0] = 0;
        break;
      }
    }
    pthread_mutex_unlock(&w->mu);
  }
  if (dur >= 0)
    cJSON_AddNumberToObject(o, "duration_ms", dur);
  else
    cJSON_AddNullToObject(o, "duration_ms");
  wui_run_meta(w, o);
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
    wui_emit_pending(w, "permission", o);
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
  wui_clear_pending_locked(w);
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
    wui_emit_pending(w, "ask_user", o);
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
  wui_clear_pending_locked(w);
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

/* True when any '/'-separated segment is "..". A substring test also
 * rejected legitimate names like "a..b.js". */
static int wui_path_escapes(const char *p) {
  while (p && *p) {
    while (*p == '/')
      p++;
    const char *e = p;
    while (*e && *e != '/')
      e++;
    if (e - p == 2 && p[0] == '.' && p[1] == '.')
      return 1;
    p = e;
  }
  return 0;
}

static int wui_serve_file(cst_http_conn_t *c, wui_t *w, const char *path) {
  if (!w->root || !path || !path[0] || wui_path_escapes(path))
    return -1;
  char full[4096];
  const char *rel = path[0] == '/' ? path + 1 : path;
  if (!rel[0])
    rel = "index.html";
  if (snprintf(full, sizeof(full), "%s/%s", w->root, rel) >=
      (int)sizeof(full))
    return -1;
  /* A symlink inside the served directory must not lead outside the root. */
  char root_real[OS_PATH_MAX], full_real[OS_PATH_MAX];
  if (os_realpath(w->root, root_real, sizeof(root_real)) != 0)
    return -1;
  if (os_realpath(full, full_real, sizeof(full_real)) != 0)
    return -1;
  os_path_norm_slashes(root_real);
  os_path_norm_slashes(full_real);
  if (!os_path_under(root_real, full_real) && strcmp(root_real, full_real) != 0)
    return -1;
  char *data = NULL;
  size_t len = 0;
  if (read_file_all(full_real, &data, &len) != 0)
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

/* UI Next (OpenUI shell) keeps a multi-MiB JS/CSS bundle on disk so it is
 * not hex-dumped into .gen/web_assets.inc. Try --web-dev root, CST_WEB_ROOT,
 * ./web, and <exe>/web. */
static int wui_ui_next_disk(cst_http_conn_t *c, wui_t *w, const char *rel) {
  if (!rel)
    return -1;
  if (strncmp(rel, "ui-next", 7) != 0 &&
      strcmp(rel, "hermit-native-bridge.js") != 0 &&
      strcmp(rel, "/hermit-native-bridge.js") != 0)
    return -1;
  char path[512];
  if (rel[0] == '/')
    snprintf(path, sizeof(path), "%s", rel);
  else
    snprintf(path, sizeof(path), "/%s", rel);

  const char *env = hermit_getenv("WEB_ROOT");
  static char exe_web[OS_PATH_MAX];
  static char share_web[OS_PATH_MAX];
  exe_web[0] = 0;
  share_web[0] = 0;
  {
    char dir[OS_PATH_MAX];
    /* Check snprintf bounds: dir is OS_PATH_MAX and "/web" may not fit
     * under musl -Werror=format-truncation. */
    if (os_exe_dir(dir, sizeof(dir)) == 0) {
      if (snprintf(exe_web, sizeof(exe_web), "%s/web", dir) >=
          (int)sizeof(exe_web))
        exe_web[0] = 0;
      /* FHS: PREFIX/bin/hermit → PREFIX/share/hermit/web */
      size_t n = strlen(dir);
      if (n >= 4 && strcmp(dir + n - 4, "/bin") == 0) {
        char prefix[OS_PATH_MAX];
        if (n - 4 < sizeof(prefix)) {
          memcpy(prefix, dir, n - 4);
          prefix[n - 4] = 0;
          if (snprintf(share_web, sizeof(share_web), "%s/share/hermit/web",
                       prefix) >= (int)sizeof(share_web))
            share_web[0] = 0;
        }
      }
    }
  }

  const char *roots[6];
  int n = 0;
  if (w->root && w->root[0])
    roots[n++] = w->root;
  if (env && env[0])
    roots[n++] = env;
  roots[n++] = "web";
  if (exe_web[0])
    roots[n++] = exe_web;
  if (share_web[0])
    roots[n++] = share_web;

  const char *saved = w->root;
  for (int i = 0; i < n; i++) {
    w->root = roots[i];
    if (wui_serve_file(c, w, path) == 0) {
      w->root = saved;
      return 0;
    }
  }
  w->root = saved;
  return -1;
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
  /* OpenUI-based preview assets (not embedded when large). */
  if (strncmp(rel, "ui-next", 7) == 0 ||
      strcmp(rel, "hermit-native-bridge.js") == 0)
    return wui_ui_next_disk(c, w, rel);
  return -1;
}

/* True when ui-next.js can be served from disk for this process. */
static int wui_ui_next_js_ready(wui_t *w) {
  /* Probe via the same roots as wui_ui_next_disk without sending. */
  char path[OS_PATH_MAX];
  const char *env = hermit_getenv("WEB_ROOT");
  char exe_web[OS_PATH_MAX];
  char share_web[OS_PATH_MAX];
  exe_web[0] = share_web[0] = 0;
  {
    char dir[OS_PATH_MAX];
    if (os_exe_dir(dir, sizeof(dir)) == 0) {
      if (snprintf(exe_web, sizeof(exe_web), "%s/web", dir) >=
          (int)sizeof(exe_web))
        exe_web[0] = 0;
      size_t n = strlen(dir);
      if (n >= 4 && strcmp(dir + n - 4, "/bin") == 0 && n - 4 < sizeof(dir)) {
        char prefix[OS_PATH_MAX];
        memcpy(prefix, dir, n - 4);
        prefix[n - 4] = 0;
        if (snprintf(share_web, sizeof(share_web), "%s/share/hermit/web",
                     prefix) >= (int)sizeof(share_web))
          share_web[0] = 0;
      }
    }
  }
  const char *roots[6];
  int nr = 0;
  if (w && w->root && w->root[0])
    roots[nr++] = w->root;
  if (env && env[0])
    roots[nr++] = env;
  roots[nr++] = "web";
  if (exe_web[0])
    roots[nr++] = exe_web;
  if (share_web[0])
    roots[nr++] = share_web;
  for (int i = 0; i < nr; i++) {
    if (snprintf(path, sizeof(path), "%s/ui-next.js", roots[i]) >=
        (int)sizeof(path))
      continue;
    FILE *f = fopen(path, "rb");
    if (f) {
      fclose(f);
      return 1;
    }
  }
  return 0;
}

/* OpenUI×Hermit shell (default / and /ui-next). */
static int h_ui_next(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (!wui_ui_next_js_ready(w)) {
    static const char help[] =
        "<!DOCTYPE html><meta charset=utf-8><title>Hermit UI Next</title>"
        "<body style=\"font:16px/1.5 system-ui;max-width:40rem;margin:3rem "
        "auto;padding:0 1rem\">"
        "<h1>UI Next 资源缺失</h1>"
        "<p><code>/ui-next.js</code> 未找到（常见于旧版 "
        "<code>install_linux.sh</code> / <code>hermit-update</code> 只装了二进制）。</p>"
        "<ol><li><code>hermit --version</code> 需 ≥ 1.4.6</li>"
        "<li>再跑一次 <code>hermit-update</code>（会装 "
        "<code>…/bin/web/ui-next.*</code>）</li>"
        "<li>或手动：把发版包 <code>web/ui-next.*</code> 放到 "
        "<code>$(dirname $(command -v hermit))/web/</code></li>"
        "<li>确认安装来自当前发版（含 UI Next 磁盘资源）</li></ol>"
        "<p>Release：<a "
        "href=\"https://github.com/WHC2006/hermit/releases/latest\">"
        "最新版本</a></p></body>";
    return cst_http_send(c, 503, "text/html; charset=utf-8", help,
                         sizeof(help) - 1);
  }
  return wui_serve_asset(c, ud, "/ui-next.html");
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

static int wui_send_obj(cst_http_conn_t *c, int status, cJSON *o);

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

/* GET /api/trajectory?session=<id>: read-only projection of a transcript (and
 * its optional metrics log). Without `session` (or with the open session's
 * id) the live session is projected; `seq` is read before the projection so a
 * client can apply only the SSE events that follow the snapshot. */
static int h_trajectory(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  const cst_agent_config_t *cfg = cst_agent_config(w->agent);
  char sid[128] = "";
  cst_agent_session_id(w->agent, sid, sizeof(sid));
  char want[160] = "";
  int have_want = cst_http_query(req, "session", want, sizeof(want)) == 0 &&
                  want[0];
  int live = !have_want || strcmp(want, sid) == 0;

  uint64_t seq = 0;
  int busy = 0;
  char metrics[OS_PATH_MAX];
  metrics[0] = 0;
  if (live) {
    pthread_mutex_lock(&w->mu);
    seq = w->seq;
    busy = w->busy;
    pthread_mutex_unlock(&w->mu);
    cst_trajectory_metrics_path(cfg->workspace_root, sid, metrics,
                                sizeof(metrics));
  }

  char *json = NULL;
  if (live) {
    json = cst_trajectory_json(cst_agent_session(w->agent), sid,
                               metrics[0] ? metrics : NULL);
  } else if (strchr(want, '/') || strchr(want, '\\') || strstr(want, "..")) {
    return cst_http_send_err(c, 400, "invalid session");
  } else {
    cst_session_info_t in;
    if (cst_agent_store_info(cfg->workspace_root, want, &in) != 0)
      return cst_http_send_err(c, 404, "no such session");
    char path[OS_PATH_MAX];
    if (cst_agent_store_path_for_id(cfg->workspace_root, want, path,
                                    sizeof(path)) != 0)
      return cst_http_send_err(c, 404, "no such session");
    if (cst_trajectory_metrics_path(cfg->workspace_root, want, metrics,
                                    sizeof(metrics)) != 0)
      metrics[0] = 0;
    json = cst_trajectory_json_path(path, want,
                                    metrics[0] ? metrics : NULL);
    if (!json)
      return cst_http_send_err(c, 404, "no such session");
  }
  if (!json)
    return cst_http_send_err(c, 500, "out of memory");

  cJSON *root = cJSON_Parse(json);
  free(json);
  if (!root)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_DeleteItemFromObjectCaseSensitive(root, "seq");
  cJSON_AddNumberToObject(root, "seq", (double)seq);
  cJSON_DeleteItemFromObjectCaseSensitive(root, "busy");
  cJSON_AddBoolToObject(root, "busy", live ? busy : 0);
  json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json)
    return cst_http_send_err(c, 500, "out of memory");
  int rc = cst_http_send_json(c, 200, json);
  free(json);
  return rc;
}

/* GET /api/tools: schema + metadata for every registered tool, used by the
 * trajectory inspector's Schema tab. `active` reflects the current config
 * (plan mode, /tools off, minimal profile, sub-agent depth). */
static int h_tools(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_agent_config_t *cfg = cst_agent_config(w->agent);
  cJSON *tools = cst_tools_detail_json(cfg);
  if (!tools)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON *root = cJSON_CreateObject();
  if (!root) {
    cJSON_Delete(tools);
    return cst_http_send_err(c, 500, "out of memory");
  }
  cJSON_AddStringToObject(root, "profile",
                          cst_tool_profile_name(cfg ? cfg->tool_profile : 0));
  cJSON_AddItemToObject(root, "tools", tools);
  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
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
   * earlier server process. A page re-reads the transcript from a snapshot
   * (see /api/session), so nothing else has to be replayed. */
  if (s.cursor == 0 || s.cursor > w->seq) {
    s.cursor = w->seq;
    /* ... except a question that is still waiting for an answer: a client
     * that only reads the stream would otherwise never see it. */
    if (w->pending_seq && w->pending_seq <= w->seq)
      s.cursor = w->pending_seq - 1;
  } else if (s.cursor < wui_first_seq(w) - 1) {
    /* Too far behind to be caught up frame by frame: the client is told to
     * take a fresh snapshot instead of silently losing the gap. */
    s.cursor = wui_first_seq(w) - 1;
    s.resync = 1;
  }
  s.next = w->subs;
  w->subs = &s;
  pthread_mutex_unlock(&w->mu);

  if (cst_http_stream_begin(c, "text/event-stream; charset=utf-8") != 0) {
    goto done;
  }
  cst_http_stream_write(c, ": cst-agent webui\n\n", 19);
  if (s.resync)
    cst_http_stream_write(c, WUI_RESYNC_FRAME, strlen(WUI_RESYNC_FRAME));
  for (;;) {
    if ((w->srv && cst_http_stopping(w->srv)) || w->stopping || s.closed)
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
  hooks.on_turn_begin = on_turn_begin;
  hooks.on_turn_end = on_turn_end_hook;
  hooks.on_error = on_error_hook;
  hooks.on_step_begin = on_step_begin_hook;
  hooks.on_step = on_step_hook;
  hooks.userdata = w;
  char err[512];
  err[0] = 0;
  wui_reset_carry(w);
  (void)cst_agent_run_turn_ex(w->agent, t->prompt, &hooks, err, sizeof(err));
  wui_reset_carry(w); /* a dangling partial character is dropped */
  /* turn_end / error / busy cleared via hooks.on_turn_end */
  free(t->prompt);
  free(t);
  pthread_mutex_lock(&w->mu);
  w->turn_live = 0;
  pthread_cond_broadcast(&w->cv);
  pthread_mutex_unlock(&w->mu);
  return NULL;
}

/* claimed: the caller holds op_busy (wui_claim); it passes to the turn, and is
 * released either way. */
static int wui_start_turn(wui_t *w, const char *text, int claimed, char *err,
                          size_t err_sz) {
  /* Any main-path turn drops the side-ask fork (design: lifecycle). */
  wui_side_ask_discard(w, "main_turn");
  pthread_mutex_lock(&w->mu);
  if (claimed)
    w->op_busy = 0;
  else if (w->busy || w->op_busy) {
    pthread_mutex_unlock(&w->mu);
    snprintf(err, err_sz, w->busy ? "a turn is already running"
                                  : "another change is running");
    return -1;
  }
  w->busy = 1;
  w->run_id++;
  w->cur_turn = 0;
  w->cur_step = 0;
  w->turn_started_ms = 0;
  memset(w->tool_times, 0, sizeof(w->tool_times));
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

/* --- side ask (旁问) — HTTP/SSE over shared cst_side_ask --------------- */

static void wui_side_emit(wui_t *w, const char *type, cJSON *data) {
  if (!data)
    data = cJSON_CreateObject();
  if (!data)
    return;
  cJSON_AddStringToObject(data, "channel", "side_ask");
  wui_emit(w, type, data);
}

static void wui_side_ask_discard(wui_t *w, const char *reason) {
  char id[64] = "";
  pthread_mutex_lock(&w->mu);
  cst_side_ask_t *ask = w->side_ask;
  w->side_ask = NULL;
  if (ask)
    snprintf(id, sizeof(id), "%s", cst_side_ask_id(ask));
  pthread_mutex_unlock(&w->mu);
  if (!ask)
    return;
  cst_side_ask_discard(&ask);
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "reason", reason ? reason : "discard");
    wui_side_emit(w, "side_ask_discarded", o);
  }
  wui_emit_state(w);
}

static void on_side_assistant_delta(const char *text, size_t len, void *ud) {
  wui_t *w = ud;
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
  wui_side_emit(w, "side_ask_delta", o);
}

static void on_side_think_delta(const char *text, size_t len, void *ud) {
  wui_t *w = ud;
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
  wui_side_emit(w, "side_ask_think_delta", o);
}

static void on_side_tool_event(const char *phase, const ctl_tool_call_t *call,
                               const char *detail, void *ud) {
  wui_t *w = ud;
  cJSON *o = call ? call_json(call) : cJSON_CreateObject();
  if (!o)
    return;
  cJSON_AddStringToObject(o, "phase", phase ? phase : "");
  if (detail)
    cJSON_AddStringToObject(o, "detail", detail);
  wui_side_emit(w, "side_ask_tool", o);
}

static void on_side_status(const char *message, void *ud) {
  wui_t *w = ud;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return;
  cJSON_AddStringToObject(o, "message", message ? message : "");
  wui_side_emit(w, "status", o);
}

static void on_side_turn_begin(const char *text, void *ud) {
  wui_t *w = ud;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return;
  cJSON_AddStringToObject(o, "text", text ? text : "");
  pthread_mutex_lock(&w->mu);
  if (w->side_ask)
    cJSON_AddStringToObject(o, "id", cst_side_ask_id(w->side_ask));
  pthread_mutex_unlock(&w->mu);
  wui_side_emit(w, "side_ask_turn_begin", o);
}

static void on_side_turn_end(int rc, const char *err, void *ud) {
  wui_t *w = ud;
  pthread_mutex_lock(&w->mu);
  cst_side_ask_t *ask = w->side_ask;
  pthread_mutex_unlock(&w->mu);
  if (ask) {
    cst_side_ask_capture_answer(ask);
    cst_side_ask_end_turn(ask);
  }
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddNumberToObject(o, "rc", rc);
    cJSON_AddStringToObject(o, "error", err ? err : "");
    if (ask) {
      cJSON_AddStringToObject(o, "id", cst_side_ask_id(ask));
      const char *ans = cst_side_ask_answer(ask);
      if (ans && ans[0])
        cJSON_AddStringToObject(o, "answer", ans);
    }
    wui_side_emit(w, "side_ask_turn_end", o);
  }
  wui_emit_state(w);
}

static void on_side_error(const char *kind, const char *message, void *ud) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return;
  cJSON_AddStringToObject(o, "kind", kind ? kind : "");
  cJSON_AddStringToObject(o, "message", message ? message : "");
  wui_side_emit((wui_t *)ud, "error", o);
}

typedef struct {
  wui_t *w;
  char *prompt;
} wui_side_turn_t;

static void *wui_side_turn_main(void *arg) {
  wui_side_turn_t *t = arg;
  wui_t *w = t->w;
  cst_agent_hooks_t hooks;
  memset(&hooks, 0, sizeof(hooks));
  hooks.on_status = on_side_status;
  hooks.on_assistant_delta = on_side_assistant_delta;
  hooks.on_think_delta = on_side_think_delta;
  hooks.on_tool_event = on_side_tool_event;
  hooks.on_turn_begin = on_side_turn_begin;
  hooks.on_turn_end = on_side_turn_end;
  hooks.on_error = on_side_error;
  hooks.userdata = w;
  char err[512];
  err[0] = 0;
  pthread_mutex_lock(&w->mu);
  cst_side_ask_t *ask = w->side_ask;
  cst_agent_t *child = ask ? cst_side_ask_agent(ask) : NULL;
  pthread_mutex_unlock(&w->mu);
  if (child)
    (void)cst_agent_run_turn_ex(child, t->prompt, &hooks, err, sizeof(err));
  else
    on_side_turn_end(-1, "side ask branch gone", w);
  free(t->prompt);
  free(t);
  if (ask)
    cst_side_ask_set_live(ask, 0);
  return NULL;
}

static int wui_side_start_turn(wui_t *w, const char *text, char *err,
                               size_t err_sz) {
  pthread_mutex_lock(&w->mu);
  cst_side_ask_t *ask = w->side_ask;
  pthread_mutex_unlock(&w->mu);
  if (!ask) {
    snprintf(err, err_sz, "no side ask branch; POST /api/side_ask/start first");
    return -1;
  }
  if (cst_side_ask_begin_turn(ask, err, err_sz) != 0)
    return -1;
  wui_side_turn_t *t = calloc(1, sizeof(*t));
  if (!t) {
    cst_side_ask_end_turn(ask);
    cst_side_ask_set_live(ask, 0);
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  t->w = w;
  t->prompt = strdup(text ? text : "");
  if (!t->prompt) {
    free(t);
    cst_side_ask_end_turn(ask);
    cst_side_ask_set_live(ask, 0);
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  pthread_t th;
  if (pthread_create(&th, NULL, wui_side_turn_main, t) != 0) {
    free(t->prompt);
    free(t);
    cst_side_ask_end_turn(ask);
    cst_side_ask_set_live(ask, 0);
    snprintf(err, err_sz, "cannot start the side ask thread");
    return -1;
  }
  pthread_detach(th);
  wui_emit_state(w);
  return 0;
}

static int h_side_ask_start(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  wui_side_ask_discard(w, "restart");
  char err[256] = "";
  cst_side_ask_t *ask = cst_side_ask_start(w->agent, err, sizeof(err));
  if (!ask) {
    if (strstr(err, "API key") || strstr(err, "模型")) {
      cJSON *o = cJSON_CreateObject();
      if (!o)
        return cst_http_send_err(c, 500, "out of memory");
      cJSON_AddStringToObject(o, "error", err);
      cJSON_AddBoolToObject(o, strstr(err, "API") ? "need_key" : "need_model",
                            1);
      return wui_send_obj(c, 400, o);
    }
    return cst_http_send_err(c, 500, err[0] ? err : "side ask start failed");
  }
  pthread_mutex_lock(&w->mu);
  w->side_ask = ask;
  pthread_mutex_unlock(&w->mu);
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddStringToObject(o, "id", cst_side_ask_id(ask));
  cJSON_AddBoolToObject(o, "read_only", 1);
  cJSON_AddNumberToObject(
      o, "seeded_messages",
      cst_session_count(cst_agent_session(cst_side_ask_agent(ask))));
  wui_emit_state(w);
  return wui_send_obj(c, 200, o);
}

static int h_side_ask_turn(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  cJSON *body = req->body_len ? cJSON_Parse(req->body) : NULL;
  const cJSON *text = body ? cJSON_GetObjectItem(body, "text") : NULL;
  if (!body || !cJSON_IsString(text) || !text->valuestring[0]) {
    cJSON_Delete(body);
    return cst_http_send_err(c, 400, "expected {\"text\": \"...\"}");
  }
  char err[256] = "";
  int rc = wui_side_start_turn(w, text->valuestring, err, sizeof(err));
  cJSON_Delete(body);
  if (rc != 0)
    return cst_http_send_err(c, 409, err);
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  pthread_mutex_lock(&w->mu);
  if (w->side_ask)
    cJSON_AddStringToObject(o, "id", cst_side_ask_id(w->side_ask));
  pthread_mutex_unlock(&w->mu);
  cJSON_AddBoolToObject(o, "ok", 1);
  return wui_send_obj(c, 202, o);
}

static int h_side_ask_inject(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  cJSON *body = req->body_len ? cJSON_Parse(req->body) : NULL;
  const cJSON *text = body ? cJSON_GetObjectItem(body, "text") : NULL;
  char *payload = NULL;
  char sid[64] = "";
  pthread_mutex_lock(&w->mu);
  cst_side_ask_t *ask = w->side_ask;
  if (ask)
    snprintf(sid, sizeof(sid), "%s", cst_side_ask_id(ask));
  if (cJSON_IsString(text) && text->valuestring[0])
    payload = strdup(text->valuestring);
  else if (ask) {
    const char *ans = cst_side_ask_answer(ask);
    if (ans && ans[0])
      payload = strdup(ans);
  }
  pthread_mutex_unlock(&w->mu);
  cJSON_Delete(body);
  if (!payload || !payload[0]) {
    free(payload);
    return cst_http_send_err(c, 400, "nothing to inject; run a side ask turn "
                                     "or pass {\"text\":\"...\"}");
  }
  if (w->busy || w->op_busy) {
    free(payload);
    return cst_http_send_err(c, 409, "main turn is busy; inject after it ends");
  }
  char err[256] = "";
  int rc = cst_side_ask_inject(w->agent, sid, payload, err, sizeof(err));
  free(payload);
  if (rc != 0)
    return cst_http_send_err(c, 500, err[0] ? err : "inject failed");
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddStringToObject(o, "id", sid);
  wui_emit_state(w);
  return wui_send_obj(c, 200, o);
}

/* GET /api/side_ask/messages — post-seed 旁问 dialogue turns only. */
static int h_side_ask_messages(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  pthread_mutex_lock(&w->mu);
  cst_side_ask_t *ask = w->side_ask;
  char *dlg = ask ? cst_side_ask_dialogue_json(ask) : strdup("[]");
  char id[64] = "";
  int seed = ask ? cst_side_ask_seed_count(ask) : 0;
  if (ask)
    snprintf(id, sizeof(id), "%s", cst_side_ask_id(ask));
  pthread_mutex_unlock(&w->mu);
  if (!dlg)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON *msgs = cJSON_Parse(dlg);
  free(dlg);
  cJSON *o = cJSON_CreateObject();
  if (!o) {
    cJSON_Delete(msgs);
    return cst_http_send_err(c, 500, "out of memory");
  }
  if (id[0])
    cJSON_AddStringToObject(o, "id", id);
  else
    cJSON_AddNullToObject(o, "id");
  cJSON_AddNumberToObject(o, "seed_count", seed);
  cJSON_AddItemToObject(o, "messages", msgs ? msgs : cJSON_CreateArray());
  return wui_send_obj(c, 200, o);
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
  /* The page is where a key gets entered when there is no console (Android,
   * a phone browser), so web mode starts without one. Say so instead of
   * letting a turn fail upstream with a 401 the page cannot act on. */
  {
    const cst_agent_config_t *cfg = cst_agent_config(w->agent);
    const char *need = !cfg->api_key[0]   ? "需要 API key"
                       : !cfg->model[0]   ? "需要选择模型"
                                          : NULL;
    if (need) {
      cJSON *o = cJSON_CreateObject();
      cJSON_Delete(body);
      if (!o)
        return cst_http_send_err(c, 500, "out of memory");
      cJSON_AddStringToObject(o, "error", need);
      cJSON_AddBoolToObject(o, !cfg->api_key[0] ? "need_key" : "need_model", 1);
      return wui_send_obj(c, 400, o);
    }
  }
  char err[256] = "";
  int rc = wui_start_turn(w, text->valuestring, 0, err, sizeof(err));
  cJSON_Delete(body);
  if (rc != 0)
    return cst_http_send_err(c, 409, err);
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddBoolToObject(o, "ok", 1);
  pthread_mutex_lock(&w->mu);
  cJSON_AddNumberToObject(o, "run_id", (double)w->run_id);
  pthread_mutex_unlock(&w->mu);
  return wui_send_obj(c, 202, o);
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

/* Normalize an API base URL from a request. An empty (or blank) value means
 * "clear the saved override and use the provider preset" and yields "". A
 * usable URL starts with http:// or https://, has a host, no whitespace or
 * query/fragment, and loses its trailing slashes. 0 ok, -1 invalid. */
static int wui_base_clean(const char *s, char *out, size_t out_sz) {
  if (!s || !out || !out_sz)
    return -1;
  while (*s == ' ' || *s == '\t')
    s++;
  size_t n = strlen(s);
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t'))
    n--;
  if (n == 0) {
    out[0] = 0;
    return 0;
  }
  size_t min = 0;
  if (n > 7 && strncmp(s, "http://", 7) == 0)
    min = 7;
  else if (n > 8 && strncmp(s, "https://", 8) == 0)
    min = 8;
  else
    return -1;
  while (n > min && s[n - 1] == '/')
    n--;
  if (n <= min || n >= out_sz || s[min] == '/')
    return -1;
  for (size_t i = 0; i < n; i++) {
    unsigned char ch = (unsigned char)s[i];
    if (ch <= 0x20 || ch == 0x7f || ch == '?' || ch == '#')
      return -1;
  }
  memcpy(out, s, n);
  out[n] = 0;
  return 0;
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
  wui_side_ask_discard(w, "session_new");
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
  /* MCP servers, plugins and the task tool are bound to a workspace */
  cst_extensions_unload();
  cst_extensions_load(cst_agent_config(w->agent), NULL, 0);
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
  if (cJSON_IsString(id)) {
    char cur[128] = "";
    cst_agent_session_id(w->agent, cur, sizeof(cur));
    /* Same-session "switch" is used by UI reload paths — keep 旁问 branch. */
    if (cur[0] && strcmp(cur, id->valuestring) != 0)
      wui_side_ask_discard(w, "session_switch");
    rc = cst_agent_switch_session(w->agent, id->valuestring);
  }
  cJSON_Delete(j);
  if (rc != 0)
    return cst_http_send_err(c, 404, "no such session");
  wui_emit_state(w);
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

/* Like wui_claim but a running turn is fine: for work that reads the session
 * object (a turn only appends to it, under its lock) or the store. */
static int wui_claim_read(wui_t *w) {
  pthread_mutex_lock(&w->mu);
  int ok = !w->op_busy;
  if (ok)
    w->op_busy = 1;
  pthread_mutex_unlock(&w->mu);
  return ok ? 0 : -1;
}

/* POST /api/sessions/rename {"id"?: "...", "title": "..."}; "" clears it. */
static int h_session_rename(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  const cJSON *id = j ? cJSON_GetObjectItem(j, "id") : NULL;
  const cJSON *title = j ? cJSON_GetObjectItem(j, "title") : NULL;
  if (!cJSON_IsString(title) || (id && !cJSON_IsString(id))) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "需要 {\"title\": \"…\", \"id\": 可选}");
  }
  if (wui_claim_read(w) != 0) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 409, "another change is running");
  }
  const cst_agent_config_t *cfg = cst_agent_config(w->agent);
  char sid[128], t[121];
  if (id && id->valuestring[0])
    snprintf(sid, sizeof(sid), "%s", id->valuestring);
  else
    cst_agent_session_id(w->agent, sid, sizeof(sid));
  size_t tn = strlen(title->valuestring);
  if (tn > sizeof(t) - 1)
    tn = cst_utf8_floor(title->valuestring, sizeof(t) - 1);
  memcpy(t, title->valuestring, tn);
  t[tn] = 0;
  cJSON_Delete(j);
  cst_session_info_t in;
  int rc = cst_agent_store_info(cfg->workspace_root, sid, &in) != 0 ? 404
           : cst_agent_store_title_set(cfg->workspace_root, sid, t) != 0 ? 500
                                                                         : 200;
  wui_release(w);
  if (rc == 404)
    return cst_http_send_err(c, 404, "no such session");
  if (rc == 500)
    return cst_http_send_err(c, 500, "cannot set the title");
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

/* POST /api/sessions/delete {"id": "..."}. Deleting the open session first
 * moves to a new one. */
static int h_session_delete_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  const cJSON *id = j ? cJSON_GetObjectItem(j, "id") : NULL;
  if (!cJSON_IsString(id) || !id->valuestring[0]) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "需要 {\"id\": \"…\"}");
  }
  char victim[128];
  snprintf(victim, sizeof(victim), "%s", id->valuestring);
  cJSON_Delete(j);
  const cst_agent_config_t *cfg = cst_agent_config(w->agent);
  cst_session_info_t in;
  if (cst_agent_store_info(cfg->workspace_root, victim, &in) != 0)
    return cst_http_send_err(c, 404, "no such session");
  char cur[128];
  cst_agent_session_id(w->agent, cur, sizeof(cur));
  int was_current = strcmp(cur, victim) == 0;
  if (was_current) {
    if (cst_agent_new_session(w->agent, cur, sizeof(cur)) != 0)
      return cst_http_send_err(c, 500, "cannot start a session");
    wui_emit_str(w, "session", "id", cur);
    wui_emit_state(w);
  }
  if (cst_agent_store_delete(cfg->workspace_root, victim) != 0)
    return cst_http_send_err(c, 500, "cannot delete the session");
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "current", cur);
  }
  return wui_send_obj(c, 200, o);
}

/* POST /api/retry {"text"?: "..."}: drop the last prompt and everything after
 * it, then run it again, or text in its place. File changes are kept. */
static int h_retry(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  const cJSON *text = j ? cJSON_GetObjectItem(j, "text") : NULL;
  if (text && (!cJSON_IsString(text) || !text->valuestring[0])) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "text 不能为空");
  }
  if (wui_claim(w) != 0) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 409, "busy: wait for the running turn");
  }
  char *prompt = cst_agent_rewind_last_turn(w->agent);
  if (!prompt) {
    wui_release(w);
    cJSON_Delete(j);
    return cst_http_send_err(c, 409, "nothing to retry");
  }
  const char *use = text ? text->valuestring : prompt;
  char err[256] = "";
  int rc = wui_start_turn(w, use, 1, err, sizeof(err));
  cJSON *o = rc == 0 ? cJSON_CreateObject() : NULL;
  if (o) {
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "text", use);
  }
  free(prompt);
  cJSON_Delete(j);
  if (rc != 0) {
    cJSON_Delete(o);
    return cst_http_send_err(c, 500, err);
  }
  pthread_mutex_lock(&w->mu);
  cJSON_AddNumberToObject(o, "run_id", (double)w->run_id);
  pthread_mutex_unlock(&w->mu);
  return wui_send_obj(c, 202, o);
}

/* GET /api/export: the open session as Markdown. */
static int h_export(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (wui_claim_read(w) != 0)
    return cst_http_send_err(c, 409, "another change is running");
  const cst_agent_config_t *cfg = cst_agent_config(w->agent);
  char sid[128];
  cst_agent_session_id(w->agent, sid, sizeof(sid));
  cst_session_info_t in;
  const char *title = sid;
  if (cst_agent_store_info(cfg->workspace_root, sid, &in) == 0)
    title = in.title[0] ? in.title : in.first_user[0] ? in.first_user : sid;
  char *md = cst_session_export_md(cst_agent_session(w->agent), title, sid,
                                   cfg->model);
  wui_release(w);
  if (!md)
    return cst_http_send_err(c, 500, "out of memory");
  int rc = cst_http_send_str(c, 200, "text/markdown; charset=utf-8", md);
  free(md);
  return rc;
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
  const cJSON *think = cJSON_GetObjectItem(j, "show_thinking");
  const cJSON *base = cJSON_GetObjectItem(j, "api_base");
  const char *bad = NULL;
  char base_clean[512] = "";
  if (cJSON_GetObjectItem(j, "provider"))
    bad = "切换提供商请用 POST /api/provider";
  else if (model && !wui_model_ok(model))
    bad = "模型名无效（1-127 个可见字符）";
  else if (effort && (!cJSON_IsString(effort) ||
                      !cst_effort_valid(effort->valuestring)))
    bad = "推理强度只能是 none / low / medium / high / xhigh / max";
  else if (base && (!cJSON_IsString(base) ||
                    wui_base_clean(base->valuestring, base_clean,
                                   sizeof(base_clean)) != 0))
    bad = "API 地址必须是 http(s):// 开头的完整 URL";
  int a = 0;
  if (!bad && approval && (!cJSON_IsString(approval) ||
                           cst_approval_parse(approval->valuestring, &a) != 0))
    bad = "审批模式只能是 ask / auto / yolo";
  if (!bad && plan && !cJSON_IsBool(plan))
    bad = "plan_mode 必须是 true 或 false";
  if (!bad && think && !cJSON_IsBool(think))
    bad = "show_thinking 必须是 true 或 false";
  if (bad) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, bad);
  }
  /* The resolved base to apply (empty request value = provider preset). */
  char base_want[512] = "";
  int base_set = base != NULL, base_changed = 0;
  if (base_set) {
    if (base_clean[0])
      snprintf(base_want, sizeof(base_want), "%s", base_clean);
    else {
      const cst_provider_t *p = cst_provider_find(cfg->provider);
      snprintf(base_want, sizeof(base_want), "%s", p ? p->api_base : "");
    }
    base_changed = strcmp(base_want, cfg->api_base) != 0;
  }
  /* the strings are read by the turn as it builds each request; approval
   * and plan mode may change mid-turn (say, to yolo at a pending gate) */
  int claimed = model || effort || base_changed;
  if (claimed && wui_claim(w) != 0) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 409,
                             "正在运行，等这一轮结束再改模型或 API 地址");
  }
  if (model)
    snprintf(cfg->model, sizeof(cfg->model), "%s", model->valuestring);
  if (effort)
    snprintf(cfg->effort, sizeof(cfg->effort), "%s", effort->valuestring);
  if (base_set) {
    snprintf(cfg->api_base, sizeof(cfg->api_base), "%s", base_want);
    /* "" clears the override: the provider preset is used from now on. */
    cst_settings_remember_base(cfg->provider, base_clean);
    cfg->api_base_explicit = 0;
  }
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
  if (think) {
    pthread_mutex_lock(&w->mu);
    w->show_thinking = cJSON_IsTrue(think) ? 1 : 0;
    pthread_mutex_unlock(&w->mu);
    cst_settings_remember_thinking(cJSON_IsTrue(think));
  }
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

/* GET /api/diff[?path=rel]: git status and the working-tree diff. git runs
 * without a shell, external diff drivers or textconv, for at most 10 s. */
#define WUI_DIFF_CAP (512u * 1024u)
static int h_diff(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  char path[1024] = "";
  cst_http_query(cst_http_request(c), "path", path, sizeof(path));
  char ws[sizeof(((cst_agent_config_t *)0)->workspace_root)];
  pthread_mutex_lock(&w->mu);
  int ok = !w->op_busy;
  if (ok)
    snprintf(ws, sizeof(ws), "%s", cst_agent_config(w->agent)->workspace_root);
  pthread_mutex_unlock(&w->mu);
  if (!ok)
    return cst_http_send_err(c, 409, "another change is running");
  os_set_run_timeout(10);
  os_run_result_t st, df;
  memset(&st, 0, sizeof(st));
  memset(&df, 0, sizeof(df));
  const char *sv[] = {"git", "status", "--short", "--untracked-files=all", NULL};
  int git = os_run_capture(ws, sv, 64 * 1024, &st) == 0 && st.exit_code == 0;
  const char *dv[] = {"git",          "--no-pager", "diff", "--no-color",
                      "--no-ext-diff", "--no-textconv", "--",
                      path[0] ? path : NULL, NULL};
  if (git)
    os_run_capture(ws, dv, WUI_DIFF_CAP, &df);
  os_set_run_timeout(0);
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddBoolToObject(o, "git", git);
    cJSON_AddStringToObject(o, "path", path);
    if (git) {
      cJSON *files = cJSON_AddArrayToObject(o, "files");
      const char *s = st.out ? st.out : "";
      while (files && *s) {
        size_t n = strcspn(s, "\n");
        if (n > 3) {
          char code[3] = {s[0], s[1], 0}, name[1024];
          snprintf(name, sizeof(name), "%.*s", (int)(n - 3), s + 3);
          cJSON *f = cJSON_CreateObject();
          if (f) {
            cJSON_AddStringToObject(f, "status", code);
            cJSON_AddStringToObject(f, "path", name);
            cJSON_AddItemToArray(files, f);
          }
        }
        s += n + (s[n] == '\n');
      }
      size_t dl = df.out ? cst_utf8_floor(df.out, df.out_len) : 0;
      char *d = malloc(dl + 1);
      if (d) {
        memcpy(d, df.out ? df.out : "", dl);
        d[dl] = 0;
        cJSON_AddStringToObject(o, "diff", d);
        free(d);
      }
      cJSON_AddBoolToObject(o, "truncated", df.out_len >= WUI_DIFF_CAP);
      if (df.exit_code != 0 && df.exit_code != 1)
        cJSON_AddNumberToObject(o, "exit", df.exit_code);
    }
  }
  os_run_result_free(&st);
  os_run_result_free(&df);
  return wui_send_obj(c, 200, o);
}

static const char *const wui_perm_names[] = {"read", "write", "shell",
                                             "net",  "ask",   "meta"};

/* GET /api/settings: what POST /api/settings can change, plus the sandbox. */
static int h_settings_get(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cst_agent_config_t *cfg = malloc(sizeof(*cfg));
  if (!cfg)
    return cst_http_send_err(c, 500, "out of memory");
  /* held to the end: an extensions reload frees the tools listed below */
  if (wui_claim_read(w) != 0) {
    free(cfg);
    return cst_http_send_err(c, 409, "正在切换设置，稍后再试");
  }
  *cfg = *cst_agent_config(w->agent);
  memset(cfg->api_key, 0, sizeof(cfg->api_key));
  cJSON *o = cJSON_CreateObject();
  if (!o) {
    wui_release(w);
    free(cfg);
    return cst_http_send_err(c, 500, "out of memory");
  }
  cJSON_AddStringToObject(o, "protocol", cst_protocol_name(cfg->protocol));
  cJSON *ps = cJSON_AddArrayToObject(o, "protocols");
  for (int p = CST_PROTO_NATIVE_EOS; ps && p <= CST_PROTO_XML; p++)
    cJSON_AddItemToArray(ps, cJSON_CreateString(cst_protocol_name(p)));
  cJSON_AddNumberToObject(o, "max_steps", cfg->max_steps);
  cJSON_AddStringToObject(o, "tool_profile",
                          cst_tool_profile_name(cfg->tool_profile));
  cJSON *pr = cJSON_AddArrayToObject(o, "profiles");
  for (int p = CST_TOOLS_DEFAULT; pr && p <= CST_TOOLS_MINIMAL; p++)
    cJSON_AddItemToArray(pr, cJSON_CreateString(cst_tool_profile_name(p)));
  cJSON_AddStringToObject(o, "mode", cst_mode_name(cfg->mode));
  cJSON *md = cJSON_AddArrayToObject(o, "modes");
  {
    char *mj = cst_modes_json();
    cJSON *ma = mj ? cJSON_Parse(mj) : NULL;
    free(mj);
    for (const cJSON *m = ma ? ma->child : NULL; md && m; m = m->next) {
      const cJSON *id = cJSON_GetObjectItemCaseSensitive(m, "id");
      if (cJSON_IsString(id))
        cJSON_AddItemToArray(md, cJSON_CreateString(id->valuestring));
    }
    cJSON_Delete(ma);
  }
  cJSON *cf = cJSON_AddObjectToObject(o, "confirm");
  if (cf) {
    cJSON_AddBoolToObject(cf, "shell", cfg->confirm_shell);
    cJSON_AddBoolToObject(cf, "write", cfg->confirm_write);
    cJSON_AddBoolToObject(cf, "net", cfg->confirm_net);
  }
  cJSON_AddStringToObject(o, "approval", cst_approval_name(cfg->approval));
  cJSON *tools = cJSON_AddArrayToObject(o, "tools");
  for (int i = 0; tools && i < cst_tool_count(); i++) {
    const cst_tool_def_t *d = cst_tool_at(i);
    cJSON *t = d ? cJSON_CreateObject() : NULL;
    if (!t)
      continue;
    const char *desc = d->desc ? d->desc : "";
    char first[160];
    size_t dl = strcspn(desc, ".\n");
    dl = cst_utf8_floor(desc, dl < sizeof(first) - 1 ? dl : sizeof(first) - 1);
    memcpy(first, desc, dl);
    first[dl] = 0;
    cJSON_AddStringToObject(t, "name", d->name);
    cJSON_AddStringToObject(t, "perm", (int)d->perm < 6 ? wui_perm_names[d->perm]
                                                         : "?");
    cJSON_AddStringToObject(t, "perm_name", cst_tool_perm_name(d));
    cJSON_AddBoolToObject(t, "on", cst_tool_active(cfg, d));
    cJSON_AddBoolToObject(t, "off", cst_tool_disabled(cfg, d->name));
    cJSON_AddStringToObject(t, "desc", first);
    if (d->platforms) {
      cJSON *pl = cJSON_AddArrayToObject(t, "platforms");
      for (int k = 0; pl && d->platforms[k]; k++)
        cJSON_AddItemToArray(pl, cJSON_CreateString(d->platforms[k]));
    }
    char why[160] = "";
    if (cst_tool_available(d, why, sizeof(why)) != 0) {
      cJSON_AddBoolToObject(t, "available", 0);
      cJSON_AddStringToObject(t, "why", why);
    } else {
      cJSON_AddBoolToObject(t, "available", 1);
    }
    if (d->params[0].name) {
      cJSON *pa = cJSON_AddArrayToObject(t, "params");
      for (int k = 0; pa && k < CST_TOOL_MAX_PARAMS && d->params[k].name; k++) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "name", d->params[k].name);
        cJSON_AddStringToObject(p, "type", d->params[k].type);
        cJSON_AddBoolToObject(p, "required", d->params[k].required);
        cJSON_AddItemToArray(pa, p);
      }
    }
    if (d->owner)
      cJSON_AddStringToObject(t, "owner", d->owner);
    cJSON_AddItemToArray(tools, t);
  }
  wui_release(w);
  int sk = cst_sandbox_probe();
  cJSON *sb = cJSON_AddObjectToObject(o, "sandbox");
  if (sb) {
    cJSON_AddStringToObject(sb, "kind", cst_sandbox_name(sk));
    cJSON_AddBoolToObject(sb, "active", sk != CST_SANDBOX_NONE);
    char *l = cst_sandbox_labels();
    if (l)
      cJSON_AddStringToObject(sb, "labels", l);
    free(l);
  }
  free(cfg);
  return wui_send_obj(c, 200, o);
}

/* POST /api/settings {protocol?, max_steps?, tool_profile?,
 * tools?: {name: on}, confirm?: {shell?, write?, net?}}. All checked before
 * any of it applies; this run only, like the TUI commands. */
static int h_settings_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cst_agent_config_t *cfg = cst_agent_config_mut(w->agent);
  cJSON *j = wui_body(c);
  if (!cJSON_IsObject(j)) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "expected a JSON object");
  }
  const cJSON *proto = cJSON_GetObjectItem(j, "protocol");
  const cJSON *steps = cJSON_GetObjectItem(j, "max_steps");
  const cJSON *prof = cJSON_GetObjectItem(j, "tool_profile");
  const cJSON *mode = cJSON_GetObjectItem(j, "mode");
  const cJSON *tools = cJSON_GetObjectItem(j, "tools");
  const cJSON *conf = cJSON_GetObjectItem(j, "confirm");
  cst_protocol_t p = cfg->protocol;
  int profile = cfg->tool_profile;
  char bad[200] = "";
  if (proto && (!cJSON_IsString(proto) ||
                cst_protocol_parse(proto->valuestring, &p) != 0))
    snprintf(bad, sizeof(bad), "未知的工具协议");
  else if (steps && (!cJSON_IsNumber(steps) || steps->valuedouble < 1 ||
                     steps->valuedouble > 1000))
    snprintf(bad, sizeof(bad), "max_steps 要在 1 到 1000 之间");
  else if (prof && (!cJSON_IsString(prof) ||
                    cst_tool_profile_parse(prof->valuestring, &profile) != 0))
    snprintf(bad, sizeof(bad), "未知的工具集（default 或 minimal）");
  else if (mode && (!cJSON_IsString(mode) ||
                    !cst_mode_valid(mode->valuestring)))
    snprintf(bad, sizeof(bad), "未知的工作模式");
  else if (tools && !cJSON_IsObject(tools))
    snprintf(bad, sizeof(bad), "tools 要是 {\"名字\": true/false}");
  else if (conf && !cJSON_IsObject(conf))
    snprintf(bad, sizeof(bad), "confirm 要是 {shell, write, net}");
  for (const cJSON *t = tools ? tools->child : NULL; !bad[0] && t; t = t->next)
    if (!cJSON_IsBool(t) || cst_tool_index(t->string) < 0)
      snprintf(bad, sizeof(bad), "未知的工具或取值：%.80s", t->string);
  for (const cJSON *t = conf ? conf->child : NULL; !bad[0] && t; t = t->next)
    if (!cJSON_IsBool(t) || (strcmp(t->string, "shell") != 0 &&
                             strcmp(t->string, "write") != 0 &&
                             strcmp(t->string, "net") != 0))
      snprintf(bad, sizeof(bad), "未知的确认项：%.80s", t->string);
  if (bad[0]) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, bad);
  }
  cfg->protocol = p;
  cfg->tool_profile = profile;
  if (mode) {
    snprintf(cfg->mode, sizeof(cfg->mode), "%s",
             cst_mode_name(mode->valuestring));
    cst_settings_remember_mode(cfg->mode);
  }
  if (steps)
    cfg->max_steps = (int)steps->valuedouble;
  for (const cJSON *t = tools ? tools->child : NULL; t; t = t->next)
    cst_tool_set_disabled(cfg, t->string, cJSON_IsFalse(t));
  for (const cJSON *t = conf ? conf->child : NULL; t; t = t->next) {
    int on = cJSON_IsTrue(t);
    if (strcmp(t->string, "shell") == 0)
      cfg->confirm_shell = on;
    else if (strcmp(t->string, "write") == 0)
      cfg->confirm_write = on;
    else
      cfg->confirm_net = on;
  }
  cJSON_Delete(j);
  wui_emit_state(w);
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

/* GET /api/permissions: the saved always-allow rules, read from disk (the
 * agent's copy is the turn's to change). */
static int h_perms_get(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  char ws[sizeof(((cst_agent_config_t *)0)->workspace_root)];
  pthread_mutex_lock(&w->mu);
  int ok = !w->op_busy;
  if (ok)
    snprintf(ws, sizeof(ws), "%s", cst_agent_config(w->agent)->workspace_root);
  pthread_mutex_unlock(&w->mu);
  if (!ok)
    return cst_http_send_err(c, 409, "another change is running");
  cst_perms_t *p = cst_perms_open(ws);
  char *d = p ? cst_perms_describe(p) : NULL;
  cst_perms_close(p);
  char path[sizeof(ws) + 32], *raw = NULL;
  size_t rn = 0;
  snprintf(path, sizeof(path), "%s/.agent/permissions.json", ws);
  cJSON *saved = read_file_all(path, &raw, &rn) == 0
                     ? cJSON_ParseWithLength(raw, rn)
                     : NULL;
  free(raw);
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddStringToObject(o, "rules", d ? d : "");
    cJSON_AddStringToObject(o, "file", ".agent/permissions.json");
    static const char *const keys[] = {"tools", "shell_prefixes"};
    for (int k = 0; k < 2; k++) {
      cJSON *arr = cJSON_AddArrayToObject(o, keys[k]);
      const cJSON *it;
      cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(saved, keys[k]))
        if (arr && cJSON_IsString(it))
          cJSON_AddItemToArray(arr, cJSON_CreateString(it->valuestring));
    }
  }
  cJSON_Delete(saved);
  free(d);
  return wui_send_obj(c, 200, o);
}

/* DELETE /api/permissions: forget every saved rule. */
static int h_perms_reset_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (cst_perms_reset(cst_agent_perms(w->agent)) != 0)
    return cst_http_send_err(c, 500, "cannot reset the rules");
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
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
  cst_settings_t saved;
  int have_saved = cst_settings_load(&saved) == 0;
  int n = cst_provider_count();
  for (int i = 0; arr && i < n; i++) {
    const cst_provider_t *p = cst_provider_at(i);
    cJSON *e = cJSON_CreateObject();
    if (!p || !e) {
      cJSON_Delete(e);
      continue;
    }
    int cur = strcmp(p->name, cfg->provider) == 0;
    char saved_base[512] = "";
    int overridden = have_saved &&
                     cst_settings_base(&saved, p->name, saved_base,
                                       sizeof(saved_base));
    cJSON_AddStringToObject(e, "name", p->name);
    cJSON_AddStringToObject(
        e, "api_base",
        overridden ? saved_base : (cur ? cfg->api_base : p->api_base));
    cJSON_AddStringToObject(e, "default_api_base", p->api_base);
    cJSON_AddBoolToObject(e, "api_base_custom", overridden ? 1 : 0);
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
    cJSON_AddStringToObject(o, "api_base", cfg->api_base);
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
  const cJSON *base = j ? cJSON_GetObjectItem(j, "api_base") : NULL;
  char base_clean[512] = "";
  if (!cJSON_IsString(name) || (key && !cJSON_IsString(key)) ||
      (base && (!cJSON_IsString(base) ||
                wui_base_clean(base->valuestring, base_clean,
                               sizeof(base_clean)) != 0))) {
    wipe_str(key);
    cJSON_Delete(j);
    return cst_http_send_err(
        c, 400,
        "需要 {\"name\": \"提供商\", \"key\": 可选, \"api_base\": 可选}");
  }
  char who[64], err[256] = "";
  snprintf(who, sizeof(who), "%s", name->valuestring);
  /* Save (or clear) the base before the switch: verification and the model
   * fetch both read the effective base from settings. Remember the old value
   * so a rejected switch does not leave a half-applied base. */
  char prev_base[512] = "";
  int had_prev = 0;
  if (base) {
    cst_settings_t before;
    if (cst_settings_load(&before) == 0)
      had_prev = cst_settings_base(&before, who, prev_base, sizeof(prev_base));
    if (cst_settings_remember_base(who, base_clean) != 0) {
      wipe_str(key);
      cJSON_Delete(j);
      return cst_http_send_err(c, 500, "API 地址没能写入 settings.json");
    }
  }
  int r = cst_ps_switch_provider(cfg, who, key ? key->valuestring : NULL, err,
                                 sizeof(err));
  if (base && r < 0)
    cst_settings_remember_base(who, had_prev ? prev_base : "");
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
  const char *bytes = req->body;
  size_t blen = req->body ? req->body_len : 0;
  char *decoded = NULL;
  /* Raw body (desktop uploads) or JSON {"name":"...","b64":"..."} so the
   * Android native bridge can carry any file through its string-only
   * request channel. */
  if (blen && req->content_type &&
      strstr(req->content_type, "application/json")) {
    cJSON *j = cJSON_ParseWithLength(bytes, blen);
    if (j && cJSON_IsObject(j) &&
        cJSON_GetObjectItemCaseSensitive(j, "b64")) {
      const cJSON *b64 = cJSON_GetObjectItemCaseSensitive(j, "b64");
      const cJSON *jn = cJSON_GetObjectItemCaseSensitive(j, "name");
      if (!cJSON_IsString(jn))
        jn = cJSON_GetObjectItemCaseSensitive(j, "filename");
      if (cJSON_IsString(jn) && jn->valuestring[0])
        snprintf(name, sizeof(name), "%s", jn->valuestring);
      if (cJSON_IsString(b64)) {
        size_t n = 0;
        char *raw = cst_base64_decode(b64->valuestring, strlen(b64->valuestring),
                                      &n);
        if (raw) {
          decoded = raw;
          bytes = raw;
          blen = n;
        }
      }
    }
    cJSON_Delete(j);
  }
  if (!bytes || blen == 0) {
    free(decoded);
    return cst_http_send_err(c, 400, "empty body");
  }
  char err[256] = "";
  int rc = cst_agent_attach_bytes(w->agent, name, bytes, blen, err,
                                  sizeof(err));
  free(decoded);
  if (rc != 0)
    return cst_http_send_err(c, 400, err[0] ? err : "cannot attach the file");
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

/* --- /init, /skill and extensions ------------------------------------------ */

static int wui_turn_reply(cst_http_conn_t *c, const char *text) {
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "text", text);
  }
  return wui_send_obj(c, 202, o);
}

/* POST /api/init: a turn that has the agent write AGENTS.md. */
static int h_init(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  char err[256] = "";
  if (wui_start_turn(w, cst_init_prompt(), 0, err, sizeof(err)) != 0)
    return cst_http_send_err(c, 409, err);
  return wui_turn_reply(c, cst_init_prompt());
}

/* POST /api/skill {"name": "...", "task"?: "..."}: a turn with the skill's
 * instructions inlined before the task. */
static int h_skill(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  const cJSON *name = j ? cJSON_GetObjectItem(j, "name") : NULL;
  const cJSON *task = j ? cJSON_GetObjectItem(j, "task") : NULL;
  if (!cJSON_IsString(name) || !name->valuestring[0] ||
      strlen(name->valuestring) > 63 || (task && !cJSON_IsString(task))) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "需要 {\"name\": \"skill 名\", \"task\": 可选}");
  }
  if (wui_claim(w) != 0) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 409, "busy: wait for the running turn");
  }
  char *p = cst_skill_prompt(cst_agent_config(w->agent)->workspace_root,
                             name->valuestring, task ? task->valuestring : "");
  cJSON_Delete(j);
  if (!p) {
    wui_release(w);
    return cst_http_send_err(c, 404, "no such skill");
  }
  char err[256] = "";
  int rc = wui_start_turn(w, p, 1, err, sizeof(err));
  rc = rc == 0 ? wui_turn_reply(c, p) : cst_http_send_err(c, 500, err);
  free(p);
  return rc;
}

static const char *wui_mcp_state(int st) {
  switch (st) {
  case CST_MCP_STARTING: return "starting";
  case CST_MCP_READY: return "ready";
  case CST_MCP_FAILED: return "failed";
  case CST_MCP_EXITED: return "exited";
  default: return "off";
  }
}

#define WUI_RUNS_MAX 64

/* GET /api/extensions: MCP servers, plugins, skills, sub-agent roles and the
 * open session's sub-agent runs. */
static int h_extensions(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (wui_claim_read(w) != 0)
    return cst_http_send_err(c, 409, "another change is running");
  const cst_agent_config_t *cfg = cst_agent_config(w->agent);
  const char *ws = cfg->workspace_root;
  char sid[128];
  cst_agent_session_id(w->agent, sid, sizeof(sid));
  cJSON *o = cJSON_CreateObject();
  cst_mcp_info_t *mi = calloc(CST_MCP_MAX, sizeof(*mi));
  cst_plugin_info_t *pi = calloc(CST_PLUGINS_MAX, sizeof(*pi));
  cst_skill_t *sk = calloc(CST_SKILLS_MAX, sizeof(*sk));
  cst_agent_role_t *ro = calloc(CST_ROLES_MAX, sizeof(*ro));
  cst_subagent_rec_t *ru = calloc(WUI_RUNS_MAX, sizeof(*ru));
  if (!o || !mi || !pi || !sk || !ro || !ru) {
    wui_release(w);
    cJSON_Delete(o);
    free(mi);
    free(pi);
    free(sk);
    free(ro);
    free(ru);
    return cst_http_send_err(c, 500, "out of memory");
  }
  cJSON_AddBoolToObject(o, "enabled", cfg->tool_profile != CST_TOOLS_MINIMAL);
  cJSON_AddBoolToObject(o, "trusted", cst_settings_trusted(ws));
  cJSON_AddStringToObject(o, "report", cst_extensions_report());
  cJSON_AddBoolToObject(o, "task_tool", cst_tool_find("task") != NULL);

  cJSON *a = cJSON_AddArrayToObject(o, "mcp");
  int n = cst_mcp_info(mi, CST_MCP_MAX);
  for (int i = 0; a && i < n; i++) {
    cJSON *e = cJSON_CreateObject();
    if (!e)
      continue;
    cJSON_AddStringToObject(e, "name", mi[i].name);
    cJSON_AddStringToObject(e, "source", mi[i].source);
    cJSON_AddStringToObject(e, "command", mi[i].command);
    cJSON_AddStringToObject(e, "state", wui_mcp_state(mi[i].state));
    cJSON_AddNumberToObject(e, "tools", mi[i].ntools);
    cJSON_AddStringToObject(e, "error", mi[i].error);
    cJSON_AddItemToArray(a, e);
  }
  a = cJSON_AddArrayToObject(o, "plugins");
  n = cst_plugins_info(pi, CST_PLUGINS_MAX);
  for (int i = 0; a && i < n; i++) {
    cJSON *e = cJSON_CreateObject();
    if (!e)
      continue;
    cJSON_AddStringToObject(e, "name", pi[i].name);
    cJSON_AddStringToObject(e, "source", pi[i].source);
    cJSON_AddStringToObject(e, "desc", pi[i].desc);
    cJSON_AddNumberToObject(e, "tools", pi[i].ntools);
    cJSON_AddNumberToObject(e, "mcp", pi[i].nmcp);
    cJSON_AddNumberToObject(e, "hooks", pi[i].nhooks);
    cJSON_AddBoolToObject(e, "skills", pi[i].nskills_root);
    if (pi[i].version[0])
      cJSON_AddStringToObject(e, "version", pi[i].version);
    cJSON *errs = cJSON_AddArrayToObject(e, "errors");
    for (int k = 0; k < pi[i].nerrors; k++)
      cJSON_AddItemToArray(errs, cJSON_CreateString(pi[i].errors[k]));
    if (pi[i].hook_error[0])
      cJSON_AddStringToObject(e, "hook_error", pi[i].hook_error);
    cJSON_AddItemToArray(a, e);
  }
  a = cJSON_AddArrayToObject(o, "skills");
  n = cst_skills_list(ws, sk, CST_SKILLS_MAX);
  for (int i = 0; a && i < n; i++) {
    cJSON *e = cJSON_CreateObject();
    if (!e)
      continue;
    cJSON_AddStringToObject(e, "name", sk[i].name);
    cJSON_AddStringToObject(e, "source", sk[i].source);
    cJSON_AddStringToObject(e, "desc", sk[i].desc);
    cJSON_AddItemToArray(a, e);
  }
  a = cJSON_AddArrayToObject(o, "roles");
  n = cst_roles_list(ws, ro, CST_ROLES_MAX);
  for (int i = 0; a && i < n; i++) {
    cJSON *e = cJSON_CreateObject();
    if (!e)
      continue;
    cJSON_AddStringToObject(e, "name", ro[i].name);
    cJSON_AddStringToObject(e, "source", ro[i].source);
    cJSON_AddStringToObject(e, "desc", ro[i].desc);
    cJSON_AddStringToObject(e, "model", ro[i].model);
    cJSON_AddStringToObject(e, "profile", ro[i].profile);
    cJSON_AddBoolToObject(e, "read_only", ro[i].read_only);
    cJSON_AddItemToArray(a, e);
  }
  cst_roles_free(ro, n);
  char *budget_json = cst_workers_budget_json(cfg);
  cJSON *budget = budget_json ? cJSON_Parse(budget_json) : NULL;
  free(budget_json);
  if (budget) cJSON_AddItemToObject(o, "worker_budget", budget);
  a = cJSON_AddArrayToObject(o, "runs");
  n = cst_subagent_list(ws, sid, ru, WUI_RUNS_MAX);
  for (int i = 0; a && i < n; i++) {
    cJSON *e = cJSON_CreateObject();
    if (!e)
      continue;
    cJSON_AddStringToObject(e, "file", ru[i].file);
    cJSON_AddStringToObject(e, "role", ru[i].role);
    cJSON_AddStringToObject(e, "desc", ru[i].desc);
    cJSON_AddStringToObject(e, "status", ru[i].status);
    cJSON_AddStringToObject(e, "provider", ru[i].provider);
    cJSON_AddStringToObject(e, "model", ru[i].model);
    cJSON_AddNumberToObject(e, "requests", ru[i].requests);
    cJSON_AddNumberToObject(e, "max_steps", ru[i].max_steps);
    cJSON_AddNumberToObject(e, "prompt_tokens", ru[i].prompt_tokens);
    if (ru[i].cache_known) {
      cJSON_AddNumberToObject(e, "cached_tokens", ru[i].cached_tokens);
      cJSON_AddNumberToObject(e, "cache_write_tokens", ru[i].cache_write_tokens);
    } else {
      cJSON_AddNullToObject(e, "cached_tokens");
      cJSON_AddNullToObject(e, "cache_write_tokens");
    }
    cJSON_AddNumberToObject(e, "output_tokens", ru[i].output_tokens);
    if (ru[i].priced) {
      cJSON_AddNumberToObject(e, "cost", ru[i].cost);
      cJSON_AddStringToObject(e, "currency", ru[i].currency);
    }
    cJSON_AddNumberToObject(e, "steps", ru[i].steps);
    cJSON_AddNumberToObject(e, "tools", ru[i].tools);
    cJSON_AddNumberToObject(e, "ms", ru[i].ms);
    cJSON_AddItemToArray(a, e);
  }
  wui_release(w);
  free(mi);
  free(pi);
  free(sk);
  free(ro);
  free(ru);
  return wui_send_obj(c, 200, o);
}

static int wui_ext_reply(wui_t *w, cst_http_conn_t *c) {
  char rep[256];
  cst_extensions_unload();
  cst_extensions_load(cst_agent_config(w->agent), rep, sizeof(rep));
  cJSON *o = cJSON_CreateObject();
  if (o) {
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddBoolToObject(
        o, "trusted",
        cst_settings_trusted(cst_agent_config(w->agent)->workspace_root));
    cJSON_AddStringToObject(o, "report", rep);
  }
  return wui_send_obj(c, 200, o);
}

/* POST /api/extensions/reload: stop MCP servers and plugins, read them and
 * the skills again. */
static int h_ext_reload_x(cst_http_conn_t *c, void *ud) {
  return wui_ext_reply(ud, c);
}

static int h_workers_get(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (wui_claim_read(w) != 0)
    return cst_http_send_err(c, 409, "another change is running");
  char *s = cst_workers_config_get(cst_agent_config(w->agent)->workspace_root);
  cJSON *j = s ? cJSON_Parse(s) : NULL;
  free(s);
  wui_release(w);
  if (!j) return cst_http_send_err(c, 400, "invalid worker configuration");
  return wui_send_obj(c, 200, j);
}
static int h_workers_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  char *s = j ? cJSON_PrintUnformatted(j) : NULL;
  char err[256] = "expected JSON configuration";
  int rc = s ? cst_workers_config_set(
      cst_agent_config(w->agent)->workspace_root, s, err, sizeof(err)) : -1;
  free(s); cJSON_Delete(j);
  if (rc != 0) return cst_http_send_err(c, 400, err);
  cst_workers_config_apply(cst_agent_config_mut(w->agent));
  return cst_http_send_str(c, 200, "application/json", "{\"ok\":true}");
}
static int h_worker_cancel(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (wui_claim_read(w) != 0)
    return cst_http_send_err(c, 409, "another change is running");
  cJSON *j = wui_body(c);
  const cJSON *id = cJSON_GetObjectItemCaseSensitive(j, "worker_id");
  char sid[128];
  cst_agent_session_id(w->agent, sid, sizeof(sid));
  int rc = cJSON_IsString(id) ? cst_worker_cancel(
      cst_agent_config(w->agent)->workspace_root, sid, id->valuestring) : -1;
  cJSON_Delete(j);
  wui_release(w);
  if (rc != 0) return cst_http_send_err(c, 404, "running worker not found");
  return cst_http_send_str(c, 200, "application/json", "{\"ok\":true}");
}

static int h_task_get(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (wui_claim_read(w)) return cst_http_send_err(c, 409, "session is changing");
  char *s = cst_runtime_json(cst_agent_config(w->agent)->runtime);
  cJSON *j = s ? cJSON_Parse(s) : NULL; free(s); wui_release(w);
  return wui_send_obj(c, 200, j ? j : cJSON_CreateObject());
}
static int h_task_control(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (wui_claim_read(w)) return cst_http_send_err(c, 409, "session is changing");
  cJSON *j = wui_body(c);
  const cJSON *msg = cJSON_GetObjectItemCaseSensitive(j, "message");
  const cJSON *ro = cJSON_GetObjectItemCaseSensitive(j, "read_only");
  const cJSON *delegate = cJSON_GetObjectItemCaseSensitive(j, "delegation");
  const cJSON *paused = cJSON_GetObjectItemCaseSensitive(j, "paused");
  int valid = cJSON_IsObject(j) && (!msg || cJSON_IsString(msg)) && (!ro || cJSON_IsBool(ro)) && (!delegate || cJSON_IsBool(delegate)) && (!paused || cJSON_IsBool(paused));
  int rc = -1;
  if (valid) {
    pthread_mutex_lock(&w->mu); int running = w->busy; pthread_mutex_unlock(&w->mu);
    if (msg && msg->valuestring[0] && !running) {
      if (ro || delegate || paused) cst_agent_control(w->agent, ro ? cJSON_IsTrue(ro) : -1, delegate ? cJSON_IsTrue(delegate) : -1, paused ? cJSON_IsTrue(paused) : -1);
      char error[256]; rc = wui_start_turn(w, msg->valuestring, 1, error, sizeof(error));
    } else if (msg && msg->valuestring[0]) rc = cst_agent_steer(w->agent, msg->valuestring, ro ? cJSON_IsTrue(ro) : -1, delegate ? cJSON_IsTrue(delegate) : -1);
    else rc = cst_agent_control(w->agent, ro ? cJSON_IsTrue(ro) : -1, delegate ? cJSON_IsTrue(delegate) : -1, paused ? cJSON_IsTrue(paused) : -1);
  }
  cJSON_Delete(j); wui_release(w);
  if (rc) return cst_http_send_err(c, 400, "expected message and/or boolean task controls");
  return cst_http_send_str(c, 202, "application/json", "{\"ok\":true}");
}
static int h_worktree(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (wui_claim(w)) return cst_http_send_err(c, 409, "wait for the active task");
  cJSON *j = wui_body(c);
  const cJSON *path = cJSON_GetObjectItemCaseSensitive(j, "worktree");
  int integrate = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "integrate"));
  const cst_agent_config_t *cfg = cst_agent_config(w->agent);
  int code = 1; char *text = NULL;
  if (cJSON_IsString(path) && (!integrate || cst_runtime_check(cfg->runtime, cst_runtime_revision(cfg->runtime), 1, 0)) && !cst_runtime_blocking_jobs_pending(cfg->runtime))
    text = cst_worktree_diff(cfg->workspace_root, path->valuestring, integrate, &code);
  cJSON_Delete(j); wui_release(w);
  cJSON *result = cJSON_CreateObject(); cJSON_AddBoolToObject(result, "ok", !code);
  cJSON_AddStringToObject(result, "output", text ? text : "task is read-only, jobs are active, or worktree is missing"); free(text);
  return wui_send_obj(c, code ? 409 : 200, result);
}
static int h_job_cancel(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (wui_claim_read(w)) return cst_http_send_err(c, 409, "session is changing");
  cJSON *j = wui_body(c); const cJSON *id = cJSON_GetObjectItemCaseSensitive(j, "job_id");
  const cJSON *force = cJSON_GetObjectItemCaseSensitive(j, "force");
  int forced = cJSON_IsTrue(force);
  char job_id[64] = "";
  if (cJSON_IsString(id))
    snprintf(job_id, sizeof(job_id), "%s", id->valuestring);
  cst_runtime_t *rt = cst_agent_config(w->agent)->runtime;
  int rc = job_id[0] ? cst_job_cancel(rt, job_id, forced, forced ? "user_force" : "user") : -1;
  char *snap = (!rc && job_id[0]) ? cst_job_read(rt, job_id, 0) : NULL;
  cJSON_Delete(j); wui_release(w);
  if (rc) return cst_http_send_err(c, 404, "active job not found");
  cJSON *o = cJSON_CreateObject();
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON *parsed = snap ? cJSON_Parse(snap) : NULL;
  free(snap);
  const cJSON *status = parsed ? cJSON_GetObjectItemCaseSensitive(parsed, "status") : NULL;
  const char *st = cJSON_IsString(status) ? status->valuestring : "cancelled";
  int protected_now = !strcmp(st, "running_protected") && !forced;
  cJSON_AddStringToObject(o, "status", st);
  cJSON_AddBoolToObject(o, "protected", protected_now);
  cJSON_AddBoolToObject(o, "cancelled", forced || !strcmp(st, "cancelled") ||
                                               strcmp(st, "running_protected") != 0);
  cJSON_AddBoolToObject(o, "requested", 1);
  cJSON_Delete(parsed);
  int out = wui_send_obj(c, 202, o);
  return out;
}
/* GET /api/jobs/output?job_id=&offset=&limit= → base64 byte slice of the
 * persisted streamed artifact (works while running and for history). */
static int h_jobs_output(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  if (wui_claim_read(w)) return cst_http_send_err(c, 409, "session is changing");
  const cst_http_req_t *req = cst_http_request(c);
  char id[64] = "", tmp[32] = "";
  if (cst_http_query(req, "job_id", id, sizeof(id)) != 0 || !id[0]) {
    wui_release(w);
    return cst_http_send_err(c, 400, "need job_id");
  }
  long offset = 0, limit = 65536;
  if (cst_http_query(req, "offset", tmp, sizeof(tmp)) == 0)
    offset = atol(tmp);
  if (cst_http_query(req, "limit", tmp, sizeof(tmp)) == 0)
    limit = atol(tmp);
  char *out = NULL;
  size_t len = 0, total = 0;
  int rc = cst_runtime_job_output(cst_agent_config(w->agent)->runtime, id,
                                  offset, limit, &out, &len, &total);
  wui_release(w);
  if (rc != 0)
    return cst_http_send_err(c, 404, "job output not found");
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "job_id", id);
  cJSON_AddNumberToObject(o, "offset", (double)offset);
  cJSON_AddNumberToObject(o, "bytes", (double)len);
  cJSON_AddNumberToObject(o, "total", (double)total);
  char *b64 = cst_base64_encode(out ? out : "", len);
  if (b64) {
    cJSON_AddStringToObject(o, "data", b64);
    cJSON_AddStringToObject(o, "encoding", "base64");
    free(b64);
  }
  cJSON_AddNumberToObject(o, "next_offset", (double)(offset + (long)len));
  cJSON_AddBoolToObject(o, "done", (size_t)(offset + (long)len) >= total);
  free(out);
  return wui_send_obj(c, 200, o);
}

/* POST /api/extensions/trust {"on": bool}: whether .agent/plugins and
 * .agent/mcp.json of this workspace load, then reload. */
static int h_ext_trust_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  const cJSON *on = j ? cJSON_GetObjectItem(j, "on") : NULL;
  if (!cJSON_IsBool(on)) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "需要 {\"on\": true 或 false}");
  }
  int want = cJSON_IsTrue(on);
  cJSON_Delete(j);
  if (cst_settings_trust(cst_agent_config(w->agent)->workspace_root, want) != 0)
    return cst_http_send_err(c, 500, "cannot save the settings");
  return wui_ext_reply(w, c);
}

/* --- packages (.hmpk) --------------------------------------------------- */

static cJSON *pkg_list_array(void) {
  char *pj = cst_pkg_list_json();
  cJSON *pa = pj ? cJSON_Parse(pj) : NULL;
  free(pj);
  return pa ? pa : cJSON_CreateArray();
}

static cJSON *pkg_modes_array(void) {
  char *mj = cst_modes_json();
  cJSON *ma = mj ? cJSON_Parse(mj) : NULL;
  free(mj);
  return ma ? ma : cJSON_CreateArray();
}

static int h_modes(cst_http_conn_t *c, void *ud) {
  (void)ud;
  char *js = cst_modes_json();
  if (!js)
    return cst_http_send_err(c, 500, "out of memory");
  int rc = cst_http_send_json(c, 200, js);
  free(js);
  return rc;
}

static int h_packages_get(cst_http_conn_t *c, void *ud) {
  (void)ud;
  char *pj = cst_pkg_list_json();
  cJSON *pa = pj ? cJSON_Parse(pj) : NULL;
  free(pj);
  cJSON *o = cJSON_CreateObject();
  if (!o) {
    cJSON_Delete(pa);
    return cst_http_send_err(c, 500, "out of memory");
  }
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddItemToObject(o, "packages", pa ? pa : cJSON_CreateArray());
  cJSON_AddItemToObject(o, "modes", pkg_modes_array());
  return wui_send_obj(c, 200, o);
}

/* Raw `.hmpk` body (or JSON {"b64":"..."} from the Android bridge);
 * validates, stages by SHA-256 and returns a preview with an install token.
 * Never installs or runs scripts. */
static int h_pkg_inspect_x(cst_http_conn_t *c, void *ud) {
  const cst_http_req_t *req = cst_http_request(c);
  (void)ud;
  unsigned char *decoded = NULL;
  const unsigned char *bytes = (const unsigned char *)req->body;
  size_t blen = req->body ? req->body_len : 0;
  if (req->body && req->body_len &&
      ((req->content_type && strstr(req->content_type, "application/json")) ||
       req->body[0] == '{')) {
    cJSON *j = cJSON_ParseWithLength(req->body, req->body_len);
    const cJSON *b64 = j ? cJSON_GetObjectItemCaseSensitive(j, "b64") : NULL;
    if (cJSON_IsString(b64)) {
      size_t n = 0;
      char *raw = cst_base64_decode(b64->valuestring, strlen(b64->valuestring),
                                    &n);
      if (raw) {
        decoded = (unsigned char *)raw;
        bytes = decoded;
        blen = n;
      }
    }
    cJSON_Delete(j);
  }
  if (!bytes || blen < 4) {
    free(decoded);
    return cst_http_send_err(c, 400, "empty .hmpk upload");
  }
  char name[256] = "upload.hmpk";
  cst_http_query(req, "name", name, sizeof(name));
  char err[CST_PKG_ERR_LEN] = "";
  char sha[65] = "";
  if (cst_pkg_stage_upload(bytes, blen, name, sha, err, sizeof(err)) != 0) {
    free(decoded);
    return cst_http_send_err(c, 400, err[0] ? err : "invalid .hmpk");
  }
  char *js = cst_pkg_inspect_json(bytes, blen, err, sizeof(err));
  free(decoded);
  cJSON *o = js ? cJSON_Parse(js) : NULL;
  free(js);
  if (!o)
    return cst_http_send_err(c, 400, err[0] ? err : "invalid .hmpk");
  cJSON_AddBoolToObject(o, "staged", 1);
  cJSON_AddStringToObject(o, "token", sha);
  return wui_send_obj(c, 200, o);
}
WUI_EXCLUSIVE(h_pkg_inspect)

/* POST /api/packages/install {"token": "<sha256>", "yes": true}. */
static int h_pkg_install_x(cst_http_conn_t *c, void *ud) {
  const cst_http_req_t *req = cst_http_request(c);
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  const cJSON *tok = j ? cJSON_GetObjectItemCaseSensitive(j, "token") : NULL;
  const cJSON *token = j ? cJSON_GetObjectItemCaseSensitive(j, "sha256") : NULL;
  if (!cJSON_IsString(tok) && cJSON_IsString(token))
    tok = token;
  const cJSON *yes = j ? cJSON_GetObjectItemCaseSensitive(j, "yes") : NULL;
  if (!j || !cJSON_IsString(tok) || !cJSON_IsTrue(yes)) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400,
                             "需要 {\"token\": \"<sha256>\", \"yes\": true}");
  }
  char err[CST_PKG_ERR_LEN] = "";
  int rc = cst_pkg_install_staged(tok->valuestring, 1, err, sizeof(err));
  cJSON_Delete(j);
  if (rc != 0)
    return cst_http_send_err(c, 400, err[0] ? err : "install failed");
  (void)req;
  cst_pkg_reload();
  cst_agent_config_t *cfg = cst_agent_config_mut(w->agent);
  if (!cst_mode_valid(cfg->mode))
    snprintf(cfg->mode, sizeof(cfg->mode), "%s", CST_DEFAULT_MODE);
  wui_emit_state(w);
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddItemToObject(o, "packages", pkg_list_array());
  return wui_send_obj(c, 200, o);
}
WUI_EXCLUSIVE(h_pkg_install)

static int h_pkg_enable_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  const cJSON *id = j ? cJSON_GetObjectItemCaseSensitive(j, "id") : NULL;
  const cJSON *on = j ? cJSON_GetObjectItemCaseSensitive(j, "on") : NULL;
  char idbuf[128] = "";
  if (cJSON_IsString(id))
    snprintf(idbuf, sizeof(idbuf), "%s", id->valuestring);
  if (!idbuf[0] && j) {
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(j, "enable");
    if (cJSON_IsString(en))
      snprintf(idbuf, sizeof(idbuf), "%s", en->valuestring);
  }
  int enable = on ? cJSON_IsTrue(on) : 1;
  const cst_http_req_t *req = cst_http_request(c);
  size_t rl = strlen(req->path);
  if (rl >= 8 && strcmp(req->path + rl - 8, "/disable") == 0)
    enable = 0;
  cJSON_Delete(j);
  if (!idbuf[0])
    return cst_http_send_err(c, 400, "expected {\"id\": \"...\"}");
  char err[CST_PKG_ERR_LEN] = "";
  if (cst_pkg_enable(idbuf, enable, err, sizeof(err)) != 0)
    return cst_http_send_err(c, 400, err[0] ? err : "enable/disable failed");
  cst_pkg_reload();
  cst_agent_config_t *cfg = cst_agent_config_mut(w->agent);
  if (!cst_mode_valid(cfg->mode))
    snprintf(cfg->mode, sizeof(cfg->mode), "%s", CST_DEFAULT_MODE);
  wui_emit_state(w);
  cJSON *o = cJSON_CreateObject();
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddItemToObject(o, "packages", pkg_list_array());
  return wui_send_obj(c, 200, o);
}
WUI_EXCLUSIVE(h_pkg_enable)

static int h_pkg_remove_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  const cJSON *id = j ? cJSON_GetObjectItemCaseSensitive(j, "id") : NULL;
  const cJSON *purge = j ? cJSON_GetObjectItemCaseSensitive(j, "purge") : NULL;
  char idbuf[128] = "";
  if (cJSON_IsString(id))
    snprintf(idbuf, sizeof(idbuf), "%s", id->valuestring);
  int do_purge = cJSON_IsTrue(purge);
  cJSON_Delete(j);
  if (!idbuf[0])
    return cst_http_send_err(c, 400, "expected {\"id\": \"...\"}");
  char err[CST_PKG_ERR_LEN] = "";
  if (cst_pkg_remove(idbuf, do_purge, err, sizeof(err)) != 0)
    return cst_http_send_err(c, 400, err[0] ? err : "remove failed");
  cst_pkg_reload();
  cst_agent_config_t *cfg = cst_agent_config_mut(w->agent);
  if (!cst_mode_valid(cfg->mode))
    snprintf(cfg->mode, sizeof(cfg->mode), "%s", CST_DEFAULT_MODE);
  wui_emit_state(w);
  cJSON *o = cJSON_CreateObject();
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddItemToObject(o, "packages", pkg_list_array());
  return wui_send_obj(c, 200, o);
}
WUI_EXCLUSIVE(h_pkg_remove)

static int h_pkg_reload_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cst_pkg_reload();
  cst_agent_config_t *cfg = cst_agent_config_mut(w->agent);
  if (!cst_mode_valid(cfg->mode))
    snprintf(cfg->mode, sizeof(cfg->mode), "%s", CST_DEFAULT_MODE);
  wui_emit_state(w);
  cJSON *o = cJSON_CreateObject();
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddItemToObject(o, "packages", pkg_list_array());
  return wui_send_obj(c, 200, o);
}
WUI_EXCLUSIVE(h_pkg_reload)

/* GET /api/packages/commands: commands contributed by loaded packages. */
static int h_pkg_commands(cst_http_conn_t *c, void *ud) {
  (void)ud;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON *arr = cJSON_AddArrayToObject(o, "commands");
  int n = cst_pkg_command_count();
  for (int i = 0; arr && i < n; i++) {
    const char *pid = NULL, *name = NULL, *desc = NULL;
    if (!cst_pkg_command_at(i, &pid, &name, &desc))
      continue;
    cJSON *e = cJSON_CreateObject();
    if (!e)
      continue;
    cJSON_AddStringToObject(e, "package", pid ? pid : "");
    cJSON_AddStringToObject(e, "name", name ? name : "");
    cJSON_AddStringToObject(e, "description", desc ? desc : "");
    cJSON_AddItemToArray(arr, e);
  }
  return wui_send_obj(c, 200, o);
}

/* POST /api/packages/run {"package"?: "...", "id"?: "...", "command": "...",
 * "args"?: ["..."]}. Runs a package-contributed command and returns its text
 * output; nothing changes in the session. */
static int h_pkg_run_x(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  (void)w;
  cJSON *j = wui_body(c);
  const cJSON *cmd = j ? cJSON_GetObjectItemCaseSensitive(j, "command") : NULL;
  const cJSON *id = j ? cJSON_GetObjectItemCaseSensitive(j, "id") : NULL;
  const cJSON *pk = j ? cJSON_GetObjectItemCaseSensitive(j, "package") : NULL;
  const cJSON *args = j ? cJSON_GetObjectItemCaseSensitive(j, "args") : NULL;
  const char *pid = NULL;
  if (cJSON_IsString(id) && id->valuestring[0])
    pid = id->valuestring;
  else if (cJSON_IsString(pk) && pk->valuestring[0])
    pid = pk->valuestring;
  if (!cJSON_IsString(cmd) || !cmd->valuestring[0] ||
      (args && !cJSON_IsArray(args))) {
    cJSON_Delete(j);
    return cst_http_send_err(
        c, 400, "expected {\"command\": \"...\", \"args\": [\"...\"]}");
  }
  int argc = cJSON_IsArray(args) ? cJSON_GetArraySize(args) : 0;
  if (argc < 0 || argc > 64) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "too many arguments");
  }
  char **argv = argc ? calloc((size_t)argc, sizeof(*argv)) : NULL;
  if (argc && !argv) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 500, "out of memory");
  }
  int bad = 0;
  for (int i = 0; i < argc; i++) {
    const cJSON *v = cJSON_GetArrayItem(args, i);
    if (!cJSON_IsString(v)) {
      bad = 1;
      break;
    }
    argv[i] = (char *)v->valuestring;
  }
  if (bad) {
    free(argv);
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "args must be strings");
  }
  char *out = NULL;
  char err[CST_PKG_ERR_LEN] = "";
  int rc = cst_pkg_run_command(pid, cmd->valuestring, argc, argv, &out, err,
                               sizeof(err));
  free(argv);
  cJSON_Delete(j);
  if (rc != 0) {
    free(out);
    return cst_http_send_err(c, 400, err[0] ? err : "package command failed");
  }
  cJSON *o = cJSON_CreateObject();
  if (!o) {
    free(out);
    return cst_http_send_err(c, 500, "out of memory");
  }
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddStringToObject(o, "output", out ? out : "");
  free(out);
  return wui_send_obj(c, 200, o);
}
WUI_EXCLUSIVE(h_pkg_run)

WUI_EXCLUSIVE(h_session_new)
WUI_EXCLUSIVE(h_workspace)
WUI_EXCLUSIVE(h_session_switch)
WUI_EXCLUSIVE(h_session_delete)
WUI_EXCLUSIVE(h_settings)
WUI_EXCLUSIVE(h_perms_reset)
WUI_EXCLUSIVE(h_ext_reload)
WUI_EXCLUSIVE(h_workers)
WUI_EXCLUSIVE(h_ext_trust)
WUI_EXCLUSIVE(h_undo)
WUI_EXCLUSIVE(h_compact)
WUI_EXCLUSIVE(h_attach_upload)
WUI_EXCLUSIVE(h_attach_clear)
WUI_EXCLUSIVE(h_provider)
WUI_EXCLUSIVE(h_key)

/* --- the forge ---------------------------------------------------------- */

/** The shell template and the store this server forges into. An option wins
 *  over the environment, which wins over the defaults; *shell is "" and
 *  *root is filled when no template is installed, so the caller can say so
 *  instead of failing at the first build. */
static void wui_forge_paths(wui_t *w, char *shell, size_t shell_sz, char *root,
                            size_t root_sz) {
  if (w->forge_shell[0])
    snprintf(shell, shell_sz, "%s", w->forge_shell);
  else if (!cst_forge_default_shell(shell, shell_sz))
    shell[0] = 0;
  if (w->forge_root[0])
    snprintf(root, root_sz, "%s", w->forge_root);
  else if (!cst_forge_default_root(root, root_sz))
    root[0] = 0;
}

/* GET /api/forge: the forged apps the store holds, plus where it looks for
 * the shell template (the page shows the reason a build cannot run). */
static int h_forge_get(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  char shell[OS_PATH_MAX], root[1024];
  wui_forge_paths(w, shell, sizeof(shell), root, sizeof(root));
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddStringToObject(o, "shell", shell);
  cJSON_AddBoolToObject(o, "ready", shell[0] != 0);
  cJSON_AddStringToObject(o, "root", root);
  cJSON *arr = cJSON_AddArrayToObject(o, "apps");
  cst_forge_app_t *apps = NULL;
  int n = 0;
  if (root[0] && arr) {
    apps = calloc(256, sizeof(*apps));
    if (apps)
      n = cst_forge_list(root, apps, 256);
  }
  for (int i = 0; i < n; i++) {
    cJSON *e = cJSON_CreateObject();
    if (!e) continue;
    cJSON_AddStringToObject(e, "sha256", apps[i].out_hex);
    cJSON_AddStringToObject(e, "id", apps[i].id);
    cJSON_AddStringToObject(e, "label", apps[i].label);
    cJSON_AddNumberToObject(e, "versionCode", apps[i].version_code);
    cJSON_AddNumberToObject(e, "bytes", (double)apps[i].bytes);
    cJSON_AddItemToArray(arr, e);
  }
  free(apps);
  return wui_send_obj(c, 200, o);
}

/* GET /api/forge/apk?sha256=<hex>[&install=SERIAL]: the APK itself, or a
 * one-tap install through adb. The digest is validated as 64 hex characters
 * before it can name a path, so no request reaches outside out/. */
static int h_forge_apk(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  char hex[128] = "", serial[256] = "";
  int install = 0;
  cst_http_query(req, "sha256", hex, sizeof(hex));
  cst_http_query(req, "install", serial, sizeof(serial));
  /* ?install=1 (or auto/default) means "the only connected device", which is
   * what the page sends: a browser has no idea what a serial looks like. */
  if (strcmp(serial, "1") == 0 || strcmp(serial, "auto") == 0 ||
      strcmp(serial, "default") == 0) {
    serial[0] = 0;
    install = 1;
  } else if (serial[0]) {
    install = 1;
  }
  if (strlen(hex) != 64)
    return cst_http_send_err(c, 400, "需要 ?sha256=<64 hex>");
  for (int i = 0; i < 64; i++)
    if (!((hex[i] >= '0' && hex[i] <= '9') || (hex[i] >= 'a' && hex[i] <= 'f')))
      return cst_http_send_err(c, 400, "sha256 必须是 64 位小写十六进制");
  char shell[OS_PATH_MAX], root[1024], path[1300];
  wui_forge_paths(w, shell, sizeof(shell), root, sizeof(root));
  int k = snprintf(path, sizeof(path), "%s/out/%s/app.apk", root, hex);
  if (!root[0] || k < 0 || (size_t)k >= sizeof(path))
    return cst_http_send_err(c, 400, "没有配置 forge store");
  os_stat_t st;
  if (os_lstat(path, &st) != 0 || !st.is_reg)
    return cst_http_send_err(c, 404, "没有这个 APK");
  if (install) {
    int rc = cst_forge_cli_install(path, serial);
    cJSON *o = cJSON_CreateObject();
    if (!o) return cst_http_send_err(c, 500, "out of memory");
    cJSON_AddBoolToObject(o, "ok", rc == 0);
    /* Two different successes, and the page has to say which: a desktop
     * finished installing, a phone has only opened its installer and is
     * waiting for the user to confirm. */
    cJSON_AddStringToObject(o, "installer",
                            cst_forge_install_is_host() ? "system" : "adb");
    if (rc != 0)
      cJSON_AddStringToObject(o, "error",
                              cst_forge_install_is_host()
                                  ? "the system installer refused it"
                                  : "adb install failed");
    return wui_send_obj(c, rc == 0 ? 200 : 500, o);
  }
  char *data = NULL;
  size_t len = 0;
  if (read_file_all(path, &data, &len) != 0)
    return cst_http_send_err(c, 500, "cannot read the APK");
  int rc = cst_http_send(c, 200, "application/vnd.android.package-archive",
                         data, len);
  free(data);
  return rc;
}

/* DELETE /api/forge?sha256=<hex>: drop one forged app from the store.
 *
 * This is the panel's "delete" and it is deliberately about the store, not
 * the device: uninstalling the APK is the platform's job (an app's own
 * `uninstall` action opens the system's remove dialog), while what lives
 * here is the build artefact. A pinned output is refused — see
 * cst_forge_store_remove. */
static int h_forge_delete(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  char hex[128] = "";
  cst_http_query(req, "sha256", hex, sizeof(hex));
  if (strlen(hex) != 64)
    return cst_http_send_err(c, 400, "需要 ?sha256=<64 hex>");
  for (int i = 0; i < 64; i++)
    if (!((hex[i] >= '0' && hex[i] <= '9') || (hex[i] >= 'a' && hex[i] <= 'f')))
      return cst_http_send_err(c, 400, "sha256 必须是 64 位小写十六进制");
  char shell[OS_PATH_MAX], root[1024];
  wui_forge_paths(w, shell, sizeof(shell), root, sizeof(root));
  if (!root[0]) return cst_http_send_err(c, 400, "没有配置 forge store");
  cst_forge_store_t st;
  char err[512] = "";
  if (cst_forge_store_open(&st, root, err, sizeof(err)) != 0)
    return cst_http_send_err(c, 500, err);
  if (cst_forge_store_remove(&st, hex, err, sizeof(err)) != 0)
    return cst_http_send_err(c, 404, err);
  char note[256];
  snprintf(note, sizeof(note), "删除了锻造应用 %.12s", hex);
  wui_emit_str(w, "status", "message", note);
  cJSON *o = cJSON_CreateObject();
  if (!o) return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddStringToObject(o, "sha256", hex);
  return wui_send_obj(c, 200, o);
}

/* POST /api/forge: the request body is the spec itself (the same JSON
 * `hermit --forge --spec` reads). Forging is CPU-bound for a second or two,
 * so it runs on the connection's own thread — the agent lock is not held
 * and a concurrent turn is unaffected. */
static int h_forge_post(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  if (!req->body_len)
    return cst_http_send_err(c, 400, "请求体应当是 app spec (JSON)");
  char shell[OS_PATH_MAX], root[1024], err[512] = "";
  wui_forge_paths(w, shell, sizeof(shell), root, sizeof(root));
  if (!shell[0])
    return cst_http_send_err(
        c, 503,
        "找不到 shell 模板：先运行 scripts/build_shell.sh，"
        "或用 --forge-shell / HERMIT_FORGE_SHELL 指定");
  cst_forge_result_t res;
  if (cst_forge_build_text(shell, (const char *)req->body, req->body_len, root,
                           &res, err, sizeof(err)) != 0)
    return cst_http_send_err(c, 400, err);
  cJSON *o = cJSON_CreateObject();
  if (!o) return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddStringToObject(o, "apk", res.apk_path);
  cJSON_AddStringToObject(o, "package", res.package);
  cJSON_AddStringToObject(o, "label", res.label);
  cJSON_AddNumberToObject(o, "versionCode", res.version_code);
  cJSON_AddNumberToObject(o, "bytes", (double)res.apk_bytes);
  cJSON_AddStringToObject(o, "sha256", res.out_hex);
  cJSON_AddBoolToObject(o, "cached", res.cached);
  {
    char note[512];
    snprintf(note, sizeof(note), "forged %s (%s, %ld bytes)%s", res.label,
             res.package, res.apk_bytes, res.cached ? " cached" : "");
    wui_emit_str(w, "status", "message", note);
  }
  return wui_send_obj(c, 200, o);
}

/* GET /api/update[?refresh=1]: is a newer release published?
 *
 * The engine never downloads or replaces a binary -- see the comment at the
 * top of src/update.c for why that split is deliberate. The reply carries
 * the running version, the published tag and where a person can read about
 * it, which is everything the page needs to say "1.2.0 is out" and nothing
 * it could use to brick an install.
 *
 * The check blocks on the network, so the answer is kept for a minute: a
 * second tap on the button in the same session costs nothing and a stale
 * reply is never shown as fresh ("cached" says which it is). A failed check
 * is not cached, so a fixed network gets a real retry. */
static int h_update(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  const cst_http_req_t *req = cst_http_request(c);
  char rf[8] = "";
  cst_http_query(req, "refresh", rf, sizeof(rf));
  /* Held across the request on purpose: two taps on the button are one
   * check, and the second one then reads the answer the first produced. */
  pthread_mutex_lock(&w->upd_mu);
  int fresh = w->upd_at > 0 && os_now_ms() - w->upd_at < 60.0 * 1000.0;
  if (!fresh || rf[0] == '1') {
    /* No agent lock: the version check touches none of the agent's state,
     * and holding it would stall a running turn for the whole timeout. */
    int rc = cst_update_check(&w->upd, rf[0] == '1' ? 15000 : 6000);
    w->upd_at = rc == 0 ? os_now_ms() : 0;
  }
  cst_update_t got = w->upd;
  int was = fresh && rf[0] != '1';
  pthread_mutex_unlock(&w->upd_mu);
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddStringToObject(o, "current", got.current);
  cJSON_AddStringToObject(o, "latest", got.latest);
  cJSON_AddStringToObject(o, "page", got.page);
  cJSON_AddStringToObject(o, "url", got.url);
  cJSON_AddBoolToObject(o, "newer", got.newer ? 1 : 0);
  cJSON_AddBoolToObject(o, "cached", was);
  cJSON_AddStringToObject(o, "platform", cst_platform_name());
  if (got.error[0])
    cJSON_AddStringToObject(o, "error", got.error);
  return wui_send_obj(c, 200, o);
}

static int h_quit(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  w->stopping = 1;
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

/* --- job lifecycle events (runtime hook thread) ------------------------- */

/* Flush the buffered raw output of job_bufs[idx]; caller must hold job_mu
 * only until released here. Returns the JSON object or NULL. */
static cJSON *wui_job_take_buf_locked(wui_t *w, int idx) {
  if (idx < 0 || idx >= 32 || !w->job_bufs[idx].used || !w->job_bufs[idx].raw.len)
    return NULL;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  cJSON_AddStringToObject(o, "job_id", w->job_bufs[idx].id);
  char *b64 = cst_base64_encode(w->job_bufs[idx].raw.buf,
                                w->job_bufs[idx].raw.len);
  if (b64) {
    cJSON_AddStringToObject(o, "data", b64);
    free(b64);
  }
  cJSON_AddNumberToObject(o, "offset", (double)w->job_bufs[idx].start);
  cJSON_AddNumberToObject(o, "bytes", (double)w->job_bufs[idx].raw.len);
  w->job_bufs[idx].start += w->job_bufs[idx].raw.len;
  w->job_bufs[idx].raw.len = 0;
  if (w->job_bufs[idx].raw.buf)
    w->job_bufs[idx].raw.buf[0] = 0;
  w->job_bufs[idx].last_ms = os_now_ms();
  return o;
}
static int wui_job_buf_find_locked(wui_t *w, const char *id, int make) {
  int free_idx = -1;
  for (int i = 0; i < 32; i++) {
    if (w->job_bufs[i].used && !strcmp(w->job_bufs[i].id, id))
      return i;
    if (!w->job_bufs[i].used && free_idx < 0)
      free_idx = i;
  }
  if (!make || free_idx < 0)
    return -1;
  memset(&w->job_bufs[free_idx], 0, sizeof(w->job_bufs[free_idx]));
  snprintf(w->job_bufs[free_idx].id, sizeof(w->job_bufs[free_idx].id), "%s", id);
  w->job_bufs[free_idx].used = 1;
  return free_idx;
}
static void wui_job_flush_id(wui_t *w, const char *id) {
  cJSON *o = NULL;
  pthread_mutex_lock(&w->job_mu);
  int idx = wui_job_buf_find_locked(w, id, 0);
  if (idx >= 0)
    o = wui_job_take_buf_locked(w, idx);
  pthread_mutex_unlock(&w->job_mu);
  if (o)
    wui_emit(w, "job_output", o);
}
static void wui_job_event(const char *type, const char *json, void *ud) {
  wui_t *w = ud;
  if (!w || !type || !json)
    return;
  cJSON *o = cJSON_Parse(json);
  if (!o)
    return;
  const char *rawjid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "job_id"));
  char jid_buf[64];
  snprintf(jid_buf, sizeof(jid_buf), "%s", rawjid ? rawjid : "");
  const char *jid = jid_buf;
  if (!strcmp(type, "job_output")) {
    const cJSON *b64 = cJSON_GetObjectItemCaseSensitive(o, "data");
    const cJSON *off = cJSON_GetObjectItemCaseSensitive(o, "offset");
    const cJSON *bg = cJSON_GetObjectItemCaseSensitive(o, "background");
    size_t n = 0;
    char *raw = cJSON_IsString(b64)
                    ? cst_base64_decode(b64->valuestring, strlen(b64->valuestring), &n)
                    : NULL;
    int flush = 0;
    if (raw && n) {
      pthread_mutex_lock(&w->job_mu);
      int idx = wui_job_buf_find_locked(w, jid, 1);
      if (idx >= 0 && idx < 32) {
        if (!w->job_bufs[idx].raw.len && cJSON_IsNumber(off))
          w->job_bufs[idx].start = (unsigned long)off->valuedouble;
        cst_buf_append(&w->job_bufs[idx].raw, raw, n);
        double now = os_now_ms();
        if (w->job_bufs[idx].raw.len >= 16384 ||
            now - w->job_bufs[idx].last_ms >= 80)
          flush = 1;
      }
      pthread_mutex_unlock(&w->job_mu);
    }
    free(raw);
    cJSON_Delete(o);
    if (flush)
      wui_job_flush_id(w, jid);
    (void)bg;
    return;
  }
  if (!strcmp(type, "job_finished")) {
    cJSON *pending = NULL;
    pthread_mutex_lock(&w->job_mu);
    int idx = wui_job_buf_find_locked(w, jid, 0);
    if (idx >= 0 && idx < 32) {
      pending = wui_job_take_buf_locked(w, idx);
      cst_buf_free(&w->job_bufs[idx].raw);
      w->job_bufs[idx].used = 0;
    }
    pthread_mutex_unlock(&w->job_mu);
    if (pending)
      wui_emit(w, "job_output", pending);
    wui_emit(w, type, o);
    wui_emit_state(w);
    return;
  }
  if (!strcmp(type, "job_queued") || !strcmp(type, "job_started")) {
    if (!strcmp(type, "job_started"))
      wui_job_flush_id(w, jid); /* stale buffer from a reused id cannot leak */
    wui_emit(w, type, o);
    return;
  }
  cJSON_Delete(o);
}
/* Flush job output that has been sitting in the coalescing buffer longer
 * than one throttle window (e.g. the final chunk of a chatty command that
 * then runs quietly for a while). Called from the host poll loop or the
 * SSE writer; wui_emit is safe to call without job_mu held. */
static void wui_job_flush_stale(wui_t *w) {
  struct {
    char id[32];
    cJSON *o;
  } ready[32];
  int n = 0;
  double now = os_now_ms();
  pthread_mutex_lock(&w->job_mu);
  for (int i = 0; i < 32; i++) {
    if (!w->job_bufs[i].used || !w->job_bufs[i].raw.len)
      continue;
    if (w->job_bufs[i].last_ms > 0 && now - w->job_bufs[i].last_ms < 80)
      continue;
    cJSON *o = wui_job_take_buf_locked(w, i);
    if (o) {
      memcpy(ready[n].id, w->job_bufs[i].id, sizeof(ready[n].id));
      ready[n].o = o;
      n++;
    }
  }
  pthread_mutex_unlock(&w->job_mu);
  for (int i = 0; i < n; i++) {
    wui_emit(w, "job_output", ready[i].o);
    (void)ready[i].id;
  }
}

/* --- interactive PTY (WebView terminal) --------------------------------- */

static void wui_pty_on_out(const char *id, const char *data, size_t n,
                           unsigned long long offset, void *ud) {
  wui_t *w = ud;
  if (!w || !id || !data || !n)
    return;
  char *b64 = cst_base64_encode(data, n);
  if (!b64)
    return;
  cJSON *o = cJSON_CreateObject();
  if (!o) {
    free(b64);
    return;
  }
  cJSON_AddStringToObject(o, "id", id);
  cJSON_AddStringToObject(o, "data", b64);
  cJSON_AddNumberToObject(o, "offset", (double)offset);
  cJSON_AddNumberToObject(o, "bytes", (double)n);
  free(b64);
  wui_emit(w, "pty_out", o);
}

static void wui_pty_on_exit(const char *id, int exit_code, void *ud) {
  wui_t *w = ud;
  if (!w || !id)
    return;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return;
  cJSON_AddStringToObject(o, "id", id);
  cJSON_AddNumberToObject(o, "exit_code", exit_code);
  wui_emit(w, "pty_exit", o);
  wui_emit_state(w);
}

static void wui_pty_hooks_install(wui_t *w) {
  cst_pty_hooks_t h;
  memset(&h, 0, sizeof(h));
  h.on_out = wui_pty_on_out;
  h.on_exit = wui_pty_on_exit;
  h.userdata = w;
  cst_pty_set_hooks(&h);
}

/* POST /api/pty/open {"cols"?, "rows"?, "cwd"?} */
static int h_pty_open(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  const cJSON *cols = j ? cJSON_GetObjectItem(j, "cols") : NULL;
  const cJSON *rows = j ? cJSON_GetObjectItem(j, "rows") : NULL;
  const cJSON *cwd = j ? cJSON_GetObjectItem(j, "cwd") : NULL;
  cst_pty_open_opts_t opts;
  memset(&opts, 0, sizeof(opts));
  if (cJSON_IsNumber(cols))
    opts.cols = cols->valueint;
  if (cJSON_IsNumber(rows))
    opts.rows = rows->valueint;
  if (cJSON_IsString(cwd) && cwd->valuestring[0])
    opts.cwd = cwd->valuestring;
  else {
    const cst_agent_config_t *cfg = cst_agent_config(w->agent);
    if (cfg && cfg->workspace_root[0])
      opts.cwd = cfg->workspace_root;
  }
  char id[32] = "", shell[OS_PATH_MAX] = "", err[192] = "";
  int rc = cst_pty_open(&opts, id, sizeof(id), shell, sizeof(shell), err,
                        sizeof(err));
  cJSON_Delete(j);
  if (rc != 0)
    return cst_http_send_err(c, 500, err[0] ? err : "cannot open PTY");
  cst_pty_info_t info;
  memset(&info, 0, sizeof(info));
  cst_pty_info(id, &info);
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cJSON_AddStringToObject(o, "id", id);
  cJSON_AddStringToObject(o, "shell", shell);
  cJSON_AddStringToObject(o, "interpreter",
                          info.interpreter[0] ? info.interpreter : "shell");
  cJSON_AddBoolToObject(o, "embedded", info.embedded != 0);
  cJSON_AddStringToObject(o, "cwd", info.cwd);
  cJSON_AddNumberToObject(o, "cols", info.cols > 0 ? info.cols : (opts.cols > 0 ? opts.cols : 80));
  cJSON_AddNumberToObject(o, "rows", info.rows > 0 ? info.rows : (opts.rows > 0 ? opts.rows : 24));
  cJSON_AddNumberToObject(o, "offset", (double)info.total_bytes);
  wui_emit_state(w);
  return wui_send_obj(c, 200, o);
}

/* POST /api/pty/input {"id":"…","data":"…"|"b64":"…"} */
static int h_pty_input(cst_http_conn_t *c, void *ud) {
  (void)ud;
  cJSON *j = wui_body(c);
  const cJSON *id = j ? cJSON_GetObjectItem(j, "id") : NULL;
  const cJSON *data = j ? cJSON_GetObjectItem(j, "data") : NULL;
  const cJSON *b64 = j ? cJSON_GetObjectItem(j, "b64") : NULL;
  if (!cJSON_IsString(id) || !id->valuestring[0]) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "need {\"id\": \"…\"}");
  }
  int rc = -1;
  if (cJSON_IsString(b64) && b64->valuestring[0]) {
    size_t n = 0;
    char *raw = cst_base64_decode(b64->valuestring, strlen(b64->valuestring),
                                  &n);
    if (!raw) {
      cJSON_Delete(j);
      return cst_http_send_err(c, 400, "bad b64");
    }
    rc = cst_pty_write(id->valuestring, raw, n);
    free(raw);
  } else if (cJSON_IsString(data)) {
    const char *s = data->valuestring ? data->valuestring : "";
    rc = cst_pty_write(id->valuestring, s, strlen(s));
  } else {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "need data or b64");
  }
  cJSON_Delete(j);
  if (rc != 0)
    return cst_http_send_err(c, 404, "no such PTY");
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

/* POST /api/pty/resize {"id":"…","cols":N,"rows":M} */
static int h_pty_resize(cst_http_conn_t *c, void *ud) {
  (void)ud;
  cJSON *j = wui_body(c);
  const cJSON *id = j ? cJSON_GetObjectItem(j, "id") : NULL;
  const cJSON *cols = j ? cJSON_GetObjectItem(j, "cols") : NULL;
  const cJSON *rows = j ? cJSON_GetObjectItem(j, "rows") : NULL;
  if (!cJSON_IsString(id) || !cJSON_IsNumber(cols) || !cJSON_IsNumber(rows)) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "need {\"id\",\"cols\",\"rows\"}");
  }
  int rc = cst_pty_resize(id->valuestring, cols->valueint, rows->valueint);
  cJSON_Delete(j);
  if (rc != 0)
    return cst_http_send_err(c, 404, "no such PTY");
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

/* POST /api/pty/close {"id":"…"} */
static int h_pty_close(cst_http_conn_t *c, void *ud) {
  wui_t *w = ud;
  cJSON *j = wui_body(c);
  const cJSON *id = j ? cJSON_GetObjectItem(j, "id") : NULL;
  if (!cJSON_IsString(id) || !id->valuestring[0]) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "need {\"id\": \"…\"}");
  }
  int rc = cst_pty_close(id->valuestring);
  cJSON_Delete(j);
  if (rc != 0)
    return cst_http_send_err(c, 404, "no such PTY");
  wui_emit_state(w);
  return cst_http_send_str(c, 200, "application/json; charset=utf-8",
                           "{\"ok\":true}");
}

/* POST /api/pty/attach {"id":"…","offset"?:N} → replay + metadata */
static int h_pty_attach(cst_http_conn_t *c, void *ud) {
  (void)ud;
  cJSON *j = wui_body(c);
  const cJSON *id = j ? cJSON_GetObjectItemCaseSensitive(j, "id") : NULL;
  const cJSON *off = j ? cJSON_GetObjectItemCaseSensitive(j, "offset") : NULL;
  if (!cJSON_IsString(id) || !id->valuestring[0]) {
    cJSON_Delete(j);
    return cst_http_send_err(c, 400, "need {\"id\": \"…\"}");
  }
  int has_offset = cJSON_IsNumber(off);
  long long offset = has_offset ? (long long)off->valuedouble : 0;
  char *replay = NULL;
  size_t replay_len = 0;
  unsigned long long replay_offset = 0, next_offset = 0;
  int reset = 0;
  cst_pty_info_t info;
  memset(&info, 0, sizeof(info));
  int rc = cst_pty_attach(id->valuestring, offset, has_offset, &replay,
                          &replay_len, &replay_offset, &next_offset, &reset,
                          &info);
  cJSON_Delete(j);
  if (rc != 0)
    return cst_http_send_err(c, 404, "no such PTY");
  cJSON *o = cJSON_CreateObject();
  if (!o) {
    free(replay);
    return cst_http_send_err(c, 500, "out of memory");
  }
  char *b64 = cst_base64_encode(replay ? replay : "", replay_len);
  free(replay);
  cJSON_AddStringToObject(o, "id", info.id);
  cJSON_AddStringToObject(o, "shell", info.shell);
  cJSON_AddStringToObject(o, "interpreter", info.interpreter);
  cJSON_AddBoolToObject(o, "embedded", info.embedded != 0);
  cJSON_AddStringToObject(o, "cwd", info.cwd);
  cJSON_AddNumberToObject(o, "cols", info.cols);
  cJSON_AddNumberToObject(o, "rows", info.rows);
  cJSON_AddBoolToObject(o, "alive", info.alive != 0);
  cJSON_AddBoolToObject(o, "exited", info.exited != 0);
  cJSON_AddNumberToObject(o, "exit_code", info.exit_code);
  cJSON_AddStringToObject(o, "replay", b64 ? b64 : "");
  free(b64);
  cJSON_AddNumberToObject(o, "replay_offset", (double)replay_offset);
  cJSON_AddNumberToObject(o, "offset", (double)next_offset);
  cJSON_AddBoolToObject(o, "reset", reset != 0);
  cJSON_AddNumberToObject(o, "total_bytes", (double)info.total_bytes);
  return wui_send_obj(c, 200, o);
}

/* GET /api/pty → {count, sessions:[…]} */
static int h_pty_list(cst_http_conn_t *c, void *ud) {
  (void)ud;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return cst_http_send_err(c, 500, "out of memory");
  cst_pty_info_t list[8];
  int n = cst_pty_list(list, 8);
  cJSON_AddNumberToObject(o, "count", n);
  cJSON *arr = cJSON_AddArrayToObject(o, "sessions");
  for (int i = 0; i < n; i++) {
    cJSON *s = cJSON_CreateObject();
    if (!s)
      continue;
    cJSON_AddStringToObject(s, "id", list[i].id);
    cJSON_AddStringToObject(s, "shell", list[i].shell);
    cJSON_AddStringToObject(s, "interpreter", list[i].interpreter);
    cJSON_AddBoolToObject(s, "embedded", list[i].embedded != 0);
    cJSON_AddStringToObject(s, "cwd", list[i].cwd);
    cJSON_AddNumberToObject(s, "cols", list[i].cols);
    cJSON_AddNumberToObject(s, "rows", list[i].rows);
    cJSON_AddBoolToObject(s, "alive", list[i].alive != 0);
    cJSON_AddBoolToObject(s, "exited", list[i].exited != 0);
    cJSON_AddNumberToObject(s, "exit_code", list[i].exit_code);
    cJSON_AddNumberToObject(s, "created_at", (double)list[i].created_wall_ms);
    cJSON_AddNumberToObject(s, "last_active", (double)list[i].last_active_ms);
    cJSON_AddNumberToObject(s, "total_bytes", (double)list[i].total_bytes);
    cJSON_AddItemToArray(arr, s);
  }
  return wui_send_obj(c, 200, o);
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
  /* An in-process call has no Host header: the caller already runs inside
   * this process (JNI on Android, a desktop window), so the loopback/DNS
   * rebinding checks do not apply to it. */
  if (!req->host)
    return 0;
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

/* Routes of the cst-webui/1 surface. Static so the two entry points (a
 * listening server and an embedded host) share exactly one table. */
static int wui_make_routes(wui_t *w, cst_http_route_t *routes, int n) {
  static const struct {
    const char *method, *path;
    cst_http_fn fn;
    size_t max_body;
  } table[] = {
      {"GET", "/", h_ui_next, 0},
      {"GET", "/ui-next", h_ui_next, 0},
      {"GET", "/ui-next/", h_ui_next, 0},
      {"GET", "/api/state", h_state, 0},
      {"GET", "/api/task", h_task_get, 0},
      {"POST", "/api/task", h_task_control, 0},
      {"POST", "/api/jobs/cancel", h_job_cancel, 0},
      {"GET", "/api/jobs/output", h_jobs_output, 0},
      {"POST", "/api/worktree", h_worktree, 0},
      {"GET", "/api/session", h_session, 0},
      {"GET", "/api/trajectory", h_trajectory, 0},
      {"GET", "/api/tools", h_tools, 0},
      {"GET", "/api/events", h_events, 0},
      {"GET", "/api/sessions", h_sessions, 0},
      {"POST", "/api/sessions/new", h_session_new, 0},
      {"POST", "/api/sessions/switch", h_session_switch, 0},
      {"POST", "/api/sessions/rename", h_session_rename, 0},
      {"POST", "/api/sessions/delete", h_session_delete, 0},
      {"POST", "/api/retry", h_retry, 0},
      {"GET", "/api/export", h_export, 0},
      {"GET", "/api/diff", h_diff, 0},
      {"GET", "/api/settings", h_settings_get, 0},
      {"POST", "/api/settings", h_settings, 0},
      {"GET", "/api/permissions", h_perms_get, 0},
      {"DELETE", "/api/permissions", h_perms_reset, 0},
      {"POST", "/api/init", h_init, 0},
      {"POST", "/api/skill", h_skill, 0},
      {"GET", "/api/extensions", h_extensions, 0},
      {"POST", "/api/extensions/reload", h_ext_reload, 0},
      {"POST", "/api/extensions/trust", h_ext_trust, 0},
      {"GET", "/api/modes", h_modes, 0},
      {"GET", "/api/packages", h_packages_get, 0},
      {"POST", "/api/packages/inspect", h_pkg_inspect, 48u * 1024u * 1024u},
      {"POST", "/api/packages/upload", h_pkg_inspect, 48u * 1024u * 1024u},
      {"POST", "/api/packages/install", h_pkg_install, 0},
      {"POST", "/api/packages/enable", h_pkg_enable, 0},
      {"POST", "/api/packages/disable", h_pkg_enable, 0},
      {"POST", "/api/packages/remove", h_pkg_remove, 0},
      {"POST", "/api/packages/reload", h_pkg_reload, 0},
      {"GET", "/api/packages/commands", h_pkg_commands, 0},
      {"POST", "/api/packages/run", h_pkg_run, 0},
      {"POST", "/api/workspace", h_workspace, 0},
      {"POST", "/api/turn", h_turn, 0},
      {"POST", "/api/side_ask/start", h_side_ask_start, 0},
      {"POST", "/api/side_ask/turn", h_side_ask_turn, 0},
      {"POST", "/api/side_ask/inject", h_side_ask_inject, 0},
      {"GET", "/api/side_ask/messages", h_side_ask_messages, 0},
      {"POST", "/api/cancel", h_cancel, 0},
      {"POST", "/api/permission", h_permission, 0},
      {"POST", "/api/ask_user", h_ask_user, 0},
      {"POST", "/api/config", h_config, 0},
      {"GET", "/api/providers", h_providers, 0},
      {"GET", "/api/workers/config", h_workers_get, 0},
      {"POST", "/api/workers/config", h_workers, 0},
      {"POST", "/api/workers/cancel", h_worker_cancel, 0},
      {"GET", "/api/models", h_models, 0},
      {"POST", "/api/provider", h_provider, 0},
      {"POST", "/api/key", h_key, 0},
      {"POST", "/api/undo", h_undo, 0},
      {"POST", "/api/compact", h_compact, 0},
      {"GET", "/api/forge", h_forge_get, 0},
      {"POST", "/api/forge", h_forge_post, 0},
      {"DELETE", "/api/forge", h_forge_delete, 0},
      {"GET", "/api/forge/apk", h_forge_apk, 0},
      {"GET", "/api/update", h_update, 0},
      {"POST", "/api/attach", h_attach_upload, 32u * 1024u * 1024u},
      {"DELETE", "/api/attach", h_attach_clear, 0},
      {"GET", "/api/pty", h_pty_list, 0},
      {"POST", "/api/pty/open", h_pty_open, 0},
      {"POST", "/api/pty/input", h_pty_input, 0},
      {"POST", "/api/pty/resize", h_pty_resize, 0},
      {"POST", "/api/pty/close", h_pty_close, 0},
      {"POST", "/api/pty/attach", h_pty_attach, 0},
      {"POST", "/api/quit", h_quit, 0},
      {"GET", "*", h_asset, 0},
  };
  const int want = (int)(sizeof(table) / sizeof(table[0]));
  if (n < want)
    return -1;
  for (int i = 0; i < want; i++) {
    routes[i].method = table[i].method;
    routes[i].path = table[i].path;
    routes[i].fn = table[i].fn;
    routes[i].ud = w;
    routes[i].max_body = table[i].max_body;
    routes[i].auth = w->need_auth || strcmp(table[i].path, "/") != 0;
  }
  /* Shell pages and static assets carry no token (ui-next reads it from the
   * URL / localStorage); h_asset checks /api/attach/ itself. */
  routes[0].auth = 0; /* / */
  routes[1].auth = 0; /* /ui-next */
  routes[2].auth = 0; /* /ui-next/ */
  routes[want - 1].auth = 0;
  return want;
}

/* Fill w from opts: everything except the listening socket. */
static wui_t *wui_new(cst_agent_t *agent, const cst_webui_opts_t *opts) {
  wui_t *w = calloc(1, sizeof(*w));
  if (!w)
    return NULL;
  pthread_mutex_init(&w->mu, NULL);
  pthread_cond_init(&w->cv, NULL);
  pthread_mutex_init(&w->upd_mu, NULL);
  pthread_mutex_init(&w->job_mu, NULL);
  w->agent = agent;
  w->perm_timeout_s = opts->perm_timeout_s;
  /* hermit_getenv returns "" when unset; only a non-empty path enables
   * --web-dev / WEB_ROOT disk serving over the embedded health page. */
  w->root = (opts->root && opts->root[0]) ? opts->root : NULL;
  if (opts->forge_shell && opts->forge_shell[0])
    snprintf(w->forge_shell, sizeof(w->forge_shell), "%s", opts->forge_shell);
  if (opts->forge_root && opts->forge_root[0])
    snprintf(w->forge_root, sizeof(w->forge_root), "%s", opts->forge_root);
  {
    cst_settings_t st;
    cst_settings_load(&st);
    w->show_thinking = st.show_thinking;
  }
  snprintf(w->host, sizeof(w->host), "%s",
           opts->host && opts->host[0] ? opts->host : "127.0.0.1");
  if (opts->token && opts->token[0]) {
    if (strlen(opts->token) >= sizeof(w->token)) {
      fprintf(stderr, "webui: the token is longer than %d characters\n",
              (int)sizeof(w->token) - 1);
      pthread_mutex_destroy(&w->upd_mu);
      pthread_cond_destroy(&w->cv);
      pthread_mutex_destroy(&w->mu);
      free(w);
      return NULL;
    }
    snprintf(w->token, sizeof(w->token), "%s", opts->token);
    w->need_auth = 1;
  } else if (strcmp(w->host, "127.0.0.1") != 0 &&
             strcmp(w->host, "localhost") != 0 && strcmp(w->host, "::1") != 0) {
    wui_make_token(w->token, sizeof(w->token));
    w->need_auth = 1;
  }
  wui_pty_hooks_install(w);
  {
    const cst_agent_config_t *cfg = cst_agent_config(agent);
    if (cfg && cfg->runtime)
      cst_runtime_set_event_hook(cfg->runtime, wui_job_event, w);
  }
  return w;
}

static void wui_free(wui_t *w) {
  if (!w)
    return;
  {
    const cst_agent_config_t *cfg = w->agent ? cst_agent_config(w->agent) : NULL;
    if (cfg && cfg->runtime)
      cst_runtime_set_event_hook(cfg->runtime, NULL, NULL);
  }
  cst_pty_close_all();
  cst_pty_set_hooks(NULL);
  wui_side_ask_discard(w, "shutdown");
  for (int i = 0; i < WUI_RING; i++)
    free(w->ring[i].frame);
  for (int i = 0; i < 32; i++)
    cst_buf_free(&w->job_bufs[i].raw);
  pthread_mutex_destroy(&w->job_mu);
  cst_buf_free(&w->live_html);
  free(w->turn_prompt);
  free(w->pending_json);
  if (w->md)
    cst_web_md_free(w->md);
  pthread_mutex_destroy(&w->upd_mu);
  pthread_cond_destroy(&w->cv);
  pthread_mutex_destroy(&w->mu);
  free(w);
}

/* Shared by cst_webui_run() (owns the process) and cst_webui_serve_begin()
 * (a native window owns it). Fills w->srv and returns the URL the page
 * loads; nothing here installs signal handlers or blocks. */
static int wui_listen(wui_t *w, const cst_webui_opts_t *opts, char *url,
                      size_t url_sz, char *err, size_t err_sz) {
  static cst_http_route_t routes[96];
  int nroutes =
      wui_make_routes(w, routes, (int)(sizeof(routes) / sizeof(routes[0])));
  if (nroutes < 0) {
    if (err && err_sz)
      snprintf(err, err_sz, "cannot build the route table");
    return -1;
  }

  cst_http_opts_t ho;
  memset(&ho, 0, sizeof(ho));
  ho.host = w->host;
  ho.port = opts->port;
  ho.max_body = 1024 * 1024;
  ho.max_conn = 32;
  ho.routes = routes;
  ho.nroutes = nroutes;
  ho.auth = wui_auth;
  ho.auth_ud = w;
  char lerr[224] = "";
  w->srv = cst_http_start(&ho, lerr, sizeof(lerr));
  if (!w->srv) {
    if (err && err_sz)
      snprintf(err, err_sz, "cannot listen on %s:%d: %s", w->host, opts->port,
               lerr[0] ? lerr : "unknown error");
    return -1;
  }
  /* With a token the page has to learn it somehow: api.js reads it from the
   * URL fragment (a fragment never reaches the server) and keeps it in
   * localStorage. Without this the desktop window -- and anything else using
   * the returned URL -- loaded the page and then got 401 on every /api call
   * whenever the server bound a non-loopback host or a token was set. */
  if (w->need_auth)
    snprintf(url, url_sz, "http://%s:%d/#token=%s",
             strcmp(w->host, "0.0.0.0") == 0 ? "127.0.0.1" : w->host,
             cst_http_port(w->srv), w->token);
  else
    snprintf(url, url_sz, "http://%s:%d/",
             strcmp(w->host, "0.0.0.0") == 0 ? "127.0.0.1" : w->host,
             cst_http_port(w->srv));
  wui_emit_state(w);
  return 0;
}

/* Stop, wait out a running turn and free the server. Returns 0, or 1 when a
 * turn or a handler refused to stop (the caller must not free the agent it
 * passed in: they still run). */
static int wui_teardown(wui_t *w) {
  int rc = 0;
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
    return 1;
  }
  if (cst_http_stop(w->srv) > 0) {
    /* a handler still runs and uses w and the agent: same as above */
    fprintf(stderr, "webui: a request did not finish in 30 s\n");
    fflush(NULL);
    return 1;
  }
  cst_http_free(w->srv);
  w->srv = NULL;
  return rc;
}

int cst_webui_serve_begin(cst_webui_ctx_t *w_, const cst_webui_opts_t *opts,
                          char *url, size_t url_sz, char *err,
                          size_t err_sz) {
  wui_t *w = w_;
  if (!w || !url || url_sz < 8) {
    if (err && err_sz)
      snprintf(err, err_sz, "no webui session");
    return -1;
  }
  cst_webui_opts_t def;
  if (!opts) {
    memset(&def, 0, sizeof(def));
    opts = &def;
  }
  if (wui_listen(w, opts, url, url_sz, err, err_sz) != 0)
    return -1;
  if (opts->prompt && opts->prompt[0]) {
    /* A window usually has no -p, but keep the flag working when it does. */
    char perr[256] = "";
    if (wui_start_turn(w, opts->prompt, 0, perr, sizeof(perr)) != 0)
      fprintf(stderr, "webui: %s\n", perr);
  }
  return 0;
}

void cst_webui_serve_end(cst_webui_ctx_t *w_) {
  wui_t *w = w_;
  if (!w)
    return;
  if (wui_teardown(w) != 0) {
    fflush(NULL);
    _Exit(1);
  }
}

int cst_webui_run(cst_agent_t *agent, const cst_webui_opts_t *opts) {
  cst_webui_opts_t def;
  if (!opts) {
    memset(&def, 0, sizeof(def));
    opts = &def;
  }
  wui_t *w = wui_new(agent, opts);
  if (!w)
    return 1;

  char url[256] = "", err[256] = "";
  if (wui_listen(w, opts, url, sizeof(url), err, sizeof(err)) != 0) {
    fprintf(stderr, "webui: %s\n", err);
    wui_free(w);
    return 1;
  }
  fprintf(stderr, "webui: %s\n", url);
  if (w->need_auth)
    fprintf(stderr, "webui: token %s  (the URL above carries it)\n", w->token);
  if (!wui_ui_next_js_ready(w)) {
    char dir[OS_PATH_MAX];
    fprintf(stderr,
            "webui: UI Next missing ui-next.js (page will be blank/help).\n"
            "       Place web/ui-next.{html,js,css} next to the binary "
            "(…/web/), or set WEB_ROOT.\n");
    if (os_exe_dir(dir, sizeof(dir)) == 0)
      fprintf(stderr, "webui: expected e.g. %s/web/ui-next.js\n", dir);
  }
  fflush(stderr);
  if (opts->open_browser)
    open_browser(url);

  if (opts->prompt && opts->prompt[0]) {
    char err2[256] = "";
    if (wui_start_turn(w, opts->prompt, 0, err2, sizeof(err2)) != 0)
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
  if (wui_teardown(w) != 0)
    _Exit(1);
  wui_free(w);
  return 0;
}

/* --- embedded host -------------------------------------------------------- */

size_t cst_webui_poll(cst_webui_ctx_t *w_, unsigned long long *cursor,
                      char *out, size_t out_sz) {
  wui_t *w = w_;
  if (!w || !cursor || !out || out_sz < 2)
    return 0;
  wui_job_flush_stale(w);
  cst_buf_t b = {0};
  pthread_mutex_lock(&w->mu);
  uint64_t last = w->seq;
  uint64_t first = wui_first_seq(w);
  /* An embedded host restarts its page from a snapshot too, so 0 means "new
   * events only" (same rule as a fresh SSE client) and a cursor past the head
   * means "start at the head". */
  int resync = 0;
  if (*cursor == 0)
    *cursor = last;
  else if (*cursor > last)
    *cursor = last;
  else if (*cursor < first - 1) {
    *cursor = first - 1;
    resync = 1;
  }
  if (resync)
    cst_buf_puts(&b, WUI_RESYNC_FRAME);
  for (uint64_t q = *cursor + 1; q <= last; q++) {
    if (q < first)
      continue;
    const char *frame = w->ring[q % WUI_RING].frame;
    if (!frame)
      continue;
    /* Only whole frames, and the cursor moves only past what was copied: a
     * frame cut in half is not an SSE event for the host, and the rest of it
     * would be lost for good because the cursor had already passed it. */
    size_t flen = strlen(frame);
    if (b.len + flen + 1 > out_sz - 1) {
      if (b.len == 0) {
        /* A single frame bigger than the host buffer: never wedge the stream
         * on it, but do not drop it silently either — tell the host to
         * resync from a snapshot. */
        if (flen > sizeof(WUI_RESYNC_FRAME) * 4)
          cst_buf_puts(&b, WUI_RESYNC_FRAME);
        *cursor = q;
        if (b.len)
          break;
        continue;
      }
      break;
    }
    cst_buf_printf(&b, "%s", frame);
    *cursor = q;
  }
  pthread_mutex_unlock(&w->mu);
  size_t n = 0;
  if (b.buf) {
    n = b.len < out_sz - 1 ? b.len : out_sz - 1;
    memcpy(out, b.buf, n);
    out[n] = 0;
  } else {
    out[0] = 0;
  }
  cst_buf_free(&b);
  return n;
}

int cst_webui_request(cst_webui_ctx_t *w_, const cst_http_reqin_t *in,
                      cst_http_resp_t *resp) {
  wui_t *w = w_;
  if (!w || !w->srv)
    return -1;
  /* /api/events is an endless stream: the embedded host polls instead. */
  if (in && in->path && strncmp(in->path, "/api/events", 11) == 0)
    return -1;
  return cst_http_call(w->srv, in, resp);
}

void cst_webui_response_free(cst_http_resp_t *resp) {
  cst_http_resp_free(resp);
}

int cst_webui_turn(cst_webui_ctx_t *w_, const char *text, char *err,
                   size_t err_sz) {
  wui_t *w = w_;
  if (!w) {
    if (err && err_sz)
      snprintf(err, err_sz, "no webui session");
    return -1;
  }
  return wui_start_turn(w, text, 0, err, err_sz);
}

int cst_webui_busy(cst_webui_ctx_t *w_) {
  wui_t *w = w_;
  if (!w)
    return 0;
  pthread_mutex_lock(&w->mu);
  int b = w->busy || w->op_busy;
  pthread_mutex_unlock(&w->mu);
  return b;
}

void cst_webui_cancel(cst_webui_ctx_t *w_) {
  wui_t *w = w_;
  if (w)
    cst_agent_request_cancel(w->agent);
}

cst_webui_ctx_t *cst_webui_open(cst_agent_t *agent,
                               const cst_webui_opts_t *opts, char *err,
                               size_t err_sz) {
  cst_webui_opts_t def;
  if (!opts) {
    memset(&def, 0, sizeof(def));
    opts = &def;
  }
  wui_t *w = wui_new(agent, opts);
  if (!w)
    return NULL;

  static cst_http_route_t routes[96];
  int nroutes = wui_make_routes(w, routes, (int)(sizeof(routes) / sizeof(routes[0])));
  if (nroutes < 0) {
    wui_free(w);
    return NULL;
  }
  cst_http_opts_t ho;
  memset(&ho, 0, sizeof(ho));
  ho.max_body = 1024 * 1024;
  ho.max_conn = 32;
  ho.routes = routes;
  ho.nroutes = nroutes;
  ho.auth = wui_auth;
  ho.auth_ud = w;
  w->srv = cst_http_embedded(&ho);
  if (!w->srv) {
    if (err)
      snprintf(err, err_sz, "cannot create the in-process server");
    wui_free(w);
    return NULL;
  }
  wui_emit_state(w);
  return w;
}

void cst_webui_close(cst_webui_ctx_t *w_) {
  wui_t *w = w_;
  if (!w)
    return;
  pthread_mutex_lock(&w->mu);
  w->stopping = 1;
  pthread_cond_broadcast(&w->cv);
  int live = w->turn_live;
  pthread_mutex_unlock(&w->mu);
  cst_agent_request_cancel(w->agent);
  if (live) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 30;
    pthread_mutex_lock(&w->mu);
    while (w->turn_live &&
           pthread_cond_timedwait(&w->cv, &w->mu, &deadline) == 0)
      ;
    pthread_mutex_unlock(&w->mu);
  }
  cst_http_stop(w->srv);
  cst_http_free(w->srv);
  wui_free(w);
}
