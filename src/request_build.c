/* Build the request that goes on the wire: the message window, text-protocol
 * frames, the frozen tools[] snapshot and the prefix-cache bookkeeping.
 * Split out of agent_loop.c (its "request building" and "prefix cache
 * bookkeeping" sections); the turn machinery stays in agent_loop.c. */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "agent_internal.h"

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_mcp.h"
#include "cst_models.h"
#include "cst_tools.h"
#include "cst_util.h"
#include "mm_tool.h"
#include "os_compat.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* --- request building ---------------------------------------------------- */

void agent_req_msgs_free(req_msgs_t *r) {
  for (int i = 0; i < r->nowned; i++)
    free(r->owned[i]);
  free(r->owned);
  free(r->msgs);
  memset(r, 0, sizeof(*r));
}

char *agent_req_own(req_msgs_t *r, char *s) {
  if (s)
    r->owned[r->nowned++] = s;
  return s;
}

char *agent_result_frame(const char *id, int exit_code, const char *body,
                          size_t n, size_t cap) {
  size_t keep = n;
  cst_buf_t b = {0};
  char note[96];
  note[0] = 0;
  if (cap && n > cap) {
    keep = cst_utf8_floor(body, cap);
    snprintf(note, sizeof(note), "\n…(%zu more bytes not shown)", n - keep);
  }
  cst_buf_printf(&b, "result %s exit=%d %zu\n", id, exit_code,
                 keep + strlen(note));
  cst_buf_append(&b, body, keep);
  cst_buf_puts(&b, note);
  cst_buf_puts(&b, "\nend");
  return cst_buf_steal(&b);
}

void agent_render_value(cst_buf_t *b, cst_protocol_t p, const char *key,
                         const char *v) {
  size_t n = strlen(v);
  if (p == CST_PROTO_XML) {
    cst_buf_printf(b, "<parameter name=\"%s\">%s</parameter>\n", key, v);
  } else if (p == CST_PROTO_CTL_HEREDOC) {
    cst_buf_printf(b, "arg %s <<EOF_%s\n%s%s", key, key, v,
                   (n && v[n - 1] == '\n') ? "" : "\n");
    cst_buf_printf(b, "EOF_%s\n", key);
  } else {
    cst_buf_printf(b, "arg %s %zu\n", key, n);
    cst_buf_append(b, v, n);
    cst_buf_puts(b, "\n");
  }
}

/* Native assistant tool_calls rendered as text-protocol syntax. */
char *agent_render_calls_as_text(cst_protocol_t p, const char *content,
                                  const char *tool_calls_json) {
  cst_buf_t b = {0};
  if (content && content[0]) {
    cst_buf_puts(&b, content);
    cst_buf_puts(&b, "\n");
  }
  cJSON *arr = cJSON_Parse(tool_calls_json);
  const cJSON *tc = NULL;
  cJSON_ArrayForEach(tc, arr) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(tc, "id");
    const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
    const cJSON *nm = cJSON_GetObjectItemCaseSensitive(fn, "name");
    const cJSON *ar = cJSON_GetObjectItemCaseSensitive(fn, "arguments");
    const char *name = cJSON_IsString(nm) ? nm->valuestring : "tool";
    if (p == CST_PROTO_XML)
      cst_buf_printf(&b, "<minimax:tool_call>\n<invoke name=\"%s\">\n", name);
    else
      cst_buf_printf(&b, "call %s %s\n",
                     cJSON_IsString(id) ? id->valuestring : "c", name);
    cJSON *args = cJSON_IsString(ar) ? cJSON_Parse(ar->valuestring) : NULL;
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, args) {
      if (cJSON_IsString(it)) {
        agent_render_value(&b, p, it->string, it->valuestring);
      } else {
        char *v = cJSON_PrintUnformatted(it);
        agent_render_value(&b, p, it->string, v ? v : "");
        free(v);
      }
    }
    cJSON_Delete(args);
    cst_buf_puts(&b, p == CST_PROTO_XML ? "</invoke>\n</minimax:tool_call>\n"
                                        : "end\n");
  }
  cJSON_Delete(arr);
  return cst_buf_steal(&b);
}

/* Notes the engine wrote on the user's behalf — task state, approvals, task
 * controls, job results — as opposed to text the person actually typed. They
 * carry a meta kind; typed prompts carry only the protocol. Renderers fold
 * them to one line, exports quote instead of using a "User" heading, and
 * rewind skips them when looking for the prompt to resend. Tool results are
 * user-role frames too but keep their own branch. */
int cst_message_is_note(const cst_message_t *m) {
  if (!m || m->role != CST_ROLE_USER || !m->meta_json || !m->meta_json[0])
    return 0;
  cJSON *o = cJSON_Parse(m->meta_json);
  if (!o)
    return 0;
  const cJSON *kind = cJSON_GetObjectItemCaseSensitive(o, "kind");
  int note = cJSON_IsString(kind) && strcmp(kind->valuestring, "tool_result") != 0;
  cJSON_Delete(o);
  return note;
}

/* Local size estimate for the window: providers report usage, but not always
 * and never before the first 400, and the usage-only trigger below then never
 * fires. Chars/4 over the same frames the request will carry. */
long agent_approx_tokens(cst_agent_t *a, int start, int n) {
  long bytes = 0;
  if (start > 0 && n > 0) {
    const cst_message_t *m0 = cst_session_get(a->session, 0);
    if (m0 && m0->role == CST_ROLE_SYSTEM && m0->content)
      bytes += (long)strlen(m0->content); /* rides along as msgs[0] */
  }
  for (int i = start; i < n; i++) {
    const cst_message_t *m = cst_session_get(a->session, i);
    if (!m)
      continue;
    if (m->content)
      bytes += (long)strlen(m->content);
    if (m->tool_calls_json)
      bytes += (long)strlen(m->tool_calls_json);
  }
  /* tools[] schema always occupies the prefix; with MCP servers attached it
   * can be tens of KB, so leaving it out badly underestimates the context. */
  if (a->tools_json)
    bytes += (long)strlen(a->tools_json);
  return bytes / 4;
}

/* A clean window start is either a real user turn (not a tool result, not a
 * [cst] note) or an assistant message. Assistant messages carrying tool_calls
 * stay paired with their tool results because request building keeps the whole
 * contiguous tool batch and never starts the loop over an orphan result. */
static int window_startable(const cst_message_t *m) {
  if (!m || m->role == CST_ROLE_SYSTEM || cst_message_is_tool_result(m) ||
      cst_message_is_note(m))
    return 0;
  return m->role == CST_ROLE_USER || m->role == CST_ROLE_ASSISTANT;
}

/* Where the request starts in the session. Normally the very first message,
 * so every request extends the previous one. CST_CTX_WINDOW=N keeps the
 * start fixed until more than N messages follow it, then jumps so N/2
 * remain: one cache miss per jump instead of one per step. When the last
 * request filled 85% of the context window the oldest half is dropped.
 * The result is always in [0, n) and never a tool result or note; if the tail
 * of the session is one big tool batch with no turn boundary after the cut,
 * the cut is skipped rather than slicing off the current step's results. */
int agent_window_start(cst_agent_t *a, int n) {
  if (n <= 0) {
    a->win_start = 0;
    return 0;
  }
  int prev = a->win_start > 0 && a->win_start < n ? a->win_start : 0;
  const char *e = hermit_getenv("CTX_WINDOW");
  int win = e ? atoi(e) : 0;
  int count = 0;
  for (int i = prev; i < n; i++)
    count += cst_session_get(a->session, i)->role != CST_ROLE_SYSTEM;
  int keep = -1;
  if (win > 0 && count > win)
    keep = win / 2 > 0 ? win / 2 : 1;
  long ctx = cst_model_context_tokens(a->cfg.model);
  long used = a->last_prompt_tokens;
  long local = agent_approx_tokens(a, prev, n);
  if (local > used)
    used = local; /* the estimate has to be able to trigger on its own */
  if (ctx > 0 && used > ctx / 100 * 85 && count > 2) {
    int half = count / 2;
    keep = keep < 0 || half < keep ? half : keep;
    a->last_prompt_tokens = 0; /* once until the next usage report */
  }
  int start = prev;
  if (keep >= 0) {
    int cut = prev, seen = 0, found_cut = 0;
    for (int i = n - 1; i >= 0; i--) {
      const cst_message_t *m = cst_session_get(a->session, i);
      if (!m || m->role == CST_ROLE_SYSTEM)
        continue;
      if (++seen >= keep) {
        cut = i;
        found_cut = 1;
        break;
      }
    }
    if (!found_cut)
      cut = 0;
    if (cut < prev)
      cut = prev; /* never move the window backwards */
    int b = -1;
    for (int i = cut; i < n; i++) {
      if (window_startable(cst_session_get(a->session, i))) {
        b = i;
        break;
      }
    }
    if (b >= 0)
      start = b;
    else if (prev > 0 && prev < n &&
             window_startable(cst_session_get(a->session, prev)))
      start = prev;
    else {
      /* Fall back to the first valid boundary in the session (skip system). */
      start = 0;
      for (int i = 0; i < n; i++) {
        if (window_startable(cst_session_get(a->session, i))) {
          start = i;
          break;
        }
      }
    }
  }
  if (start >= n)
    start = prev < n ? prev : 0;
  a->win_start = start;
  return start;
}

/* The first session message the next request will carry. Exposed so a test can
 * pin the two rules that are easy to break: the local estimate must be able to
 * trigger a trim on its own, and the trim must not start on a tool result. */
int cst_agent_window_start(cst_agent_t *a) {
  if (!a || !a->session)
    return 0;
  return agent_window_start(a, cst_session_count(a->session));
}

static void push_text_result(cst_agent_t *a, req_msgs_t *r,
                             const cst_message_t *m) {
  cst_message_t mm = *m;
  mm.prefix = 0;
  /* Text-protocol sessions already persist user results as "result ... end"
   * frames; only convert native CST_ROLE_TOOL rows from a switched session. */
  if (m->role == CST_ROLE_TOOL) {
    int code = 0;
    const char *ex = m->content ? strstr(m->content, " exit=") : NULL;
    if (ex)
      code = atoi(ex + 6);
    const char *body = m->content ? m->content : "";
    const char *nl = strchr(body, '\n');
    if (strncmp(body, "[tool ", 6) == 0 && nl)
      body = nl + 1;
    mm.role = CST_ROLE_USER;
    mm.content = agent_req_own(r, agent_result_frame(m->tool_call_id, code, body,
                                     strlen(body), a->cfg.tool_out_cap));
  } else {
    mm.role = CST_ROLE_USER;
  }
  r->msgs[r->n++] = mm;
}

int agent_build_request_msgs(cst_agent_t *a, cst_protocol_t proto,
                             const char *nudge, req_msgs_t *r) {
  memset(r, 0, sizeof(*r));
  int n = cst_session_count(a->session);
  int n_ids = 0;
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(a->session, i);
    if (m && m->role == CST_ROLE_ASSISTANT && m->tool_calls_json) {
      cJSON *arr = cJSON_Parse(m->tool_calls_json);
      const cJSON *it = NULL;
      cJSON_ArrayForEach(it, arr) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (cJSON_IsString(id) && id->valuestring && id->valuestring[0])
          n_ids++;
      }
      cJSON_Delete(arr);
    }
  }
  r->msgs = calloc((size_t)n + (size_t)n_ids + 16, sizeof(cst_message_t));
  r->owned = calloc((size_t)2 * (size_t)n + (size_t)n_ids + 32, sizeof(char *));
  if (!r->msgs || !r->owned) {
    agent_req_msgs_free(r);
    return -1;
  }
  /* the system prompt frozen in the session (see ensure_system) */
  const cst_message_t *sys = NULL;
  for (int i = 0; i < n && !sys; i++) {
    const cst_message_t *m = cst_session_get(a->session, i);
    if (m->role == CST_ROLE_SYSTEM)
      sys = m;
  }
  r->msgs[r->n].role = CST_ROLE_SYSTEM;
  r->msgs[r->n].content =
      sys ? sys->content
          : agent_req_own(r, cst_agent_build_prompt(&a->cfg, proto, a->notes));
  r->n++;

  int text_proto = cst_protocol_is_text(proto);
  int wstart = agent_window_start(a, n);
  /* The window trims the oldest half when the prompt grows; the original
   * task message is not "oldest half" material, it is what the whole session
   * is answering. Carry it ahead of the surviving window when the cut would
   * have dropped it. */
  if (wstart > 0) {
    for (int i = 0; i < n && i < wstart; i++) {
      const cst_message_t *m = cst_session_get(a->session, i);
      if (m && m->role == CST_ROLE_USER && !m->tool_call_id[0] &&
          !cst_message_is_note(m) &&
          (strncmp(m->content ? m->content : "", "[session compacted", 18) !=
           0)) {
        cst_message_t tm = *m;
        tm.prefix = 0;
        r->msgs[r->n++] = tm;
        break;
      }
    }
  }

  for (int i = wstart; i < n;) {
    const cst_message_t *m = cst_session_get(a->session, i);
    if (!m || m->role == CST_ROLE_SYSTEM) {
      i++;
      continue;
    }
    if (text_proto) {
      cst_message_t mm = *m;
      mm.prefix = 0;
      if (m->role == CST_ROLE_ASSISTANT && m->tool_calls_json) {
        mm.content = agent_req_own(r, agent_render_calls_as_text(proto, m->content,
                                                 m->tool_calls_json));
        mm.tool_calls_json = NULL;
        r->msgs[r->n++] = mm;
        /* Keep results immediately after their native call batch. */
        int j = i + 1;
        for (; j < n; j++) {
          const cst_message_t *tm = cst_session_get(a->session, j);
          if (!cst_message_is_tool_result(tm))
            break;
          push_text_result(a, r, tm);
        }
        i = j;
        continue;
      }
      if (m->role == CST_ROLE_TOOL) {
        push_text_result(a, r, m);
        i++;
        continue;
      }
      r->msgs[r->n++] = mm;
      i++;
      continue;
    }

    /* Native protocols: strict pairing between assistant tool_calls and the
     * immediately following tool results. Orphan tool results are dropped and
     * missing ones (interrupted turn, partial compaction) get a placeholder so
     * the provider never rejects an unanswered tool_use. */
    if (cst_message_is_tool_result(m)) {
      i++;
      continue;
    }
    if (m->role == CST_ROLE_ASSISTANT && m->tool_calls_json) {
      cJSON *arr = cJSON_Parse(m->tool_calls_json);
      const cJSON *it = NULL;
      int k = 0;
      cJSON_ArrayForEach(it, arr) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (cJSON_IsString(id) && id->valuestring && id->valuestring[0])
          k++;
      }
      const char **ids = calloc((size_t)(k ? k : 1), sizeof(char *));
      int *answered = calloc((size_t)(k ? k : 1), sizeof(int));
      int t_idx = 0;
      cJSON_ArrayForEach(it, arr) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (cJSON_IsString(id) && id->valuestring && id->valuestring[0])
          ids[t_idx++] = id->valuestring;
      }
      if (k > 0 && ids && answered) {
        r->msgs[r->n++] = *m;
        r->msgs[r->n - 1].prefix = 0;
        int j = i + 1;
        for (; j < n; j++) {
          const cst_message_t *tm = cst_session_get(a->session, j);
          if (!cst_message_is_tool_result(tm))
            break;
          int hit = -1;
          for (int t = 0; t < k; t++)
            if (!answered[t] && strcmp(ids[t], tm->tool_call_id) == 0) {
              hit = t;
              break;
            }
          if (hit >= 0) {
            cst_message_t rm = *tm;
            rm.role = CST_ROLE_TOOL;
            rm.prefix = 0;
            r->msgs[r->n++] = rm;
            answered[hit] = 1;
          }
        }
        for (int t = 0; t < k; t++) {
          if (!answered[t]) {
            cst_message_t sm;
            memset(&sm, 0, sizeof(sm));
            sm.role = CST_ROLE_TOOL;
            snprintf(sm.tool_call_id, sizeof(sm.tool_call_id), "%s", ids[t]);
            sm.content = agent_req_own(r, strdup("[cst: tool result omitted "
                                                 "(interrupted or trimmed)]"));
            r->msgs[r->n++] = sm;
          }
        }
        i = j;
      } else {
        /* Malformed tool_calls JSON: emit as plain assistant text so no
         * unanswered tool_use blocks are sent on the wire. */
        cst_message_t mm = *m;
        mm.tool_calls_json = NULL;
        mm.prefix = 0;
        r->msgs[r->n++] = mm;
        i++;
      }
      free(ids);
      free(answered);
      cJSON_Delete(arr);
      continue;
    }
    cst_message_t mm = *m;
    mm.prefix = 0;
    r->msgs[r->n++] = mm;
    i++;
  }

  /* Anthropic requires the first non-system message to be a user turn. */
  if (r->n > 1 && r->msgs[1].role != CST_ROLE_USER) {
    memmove(&r->msgs[2], &r->msgs[1],
            (size_t)(r->n - 1) * sizeof(cst_message_t));
    memset(&r->msgs[1], 0, sizeof(cst_message_t));
    r->msgs[1].role = CST_ROLE_USER;
    r->msgs[1].content =
        agent_req_own(r, strdup("[cst: earlier context omitted]"));
    r->n++;
  }

  if (nudge) {
    r->msgs[r->n].role = CST_ROLE_USER;
    r->msgs[r->n].content = (char *)nudge;
    r->n++;
    r->ntail++;
  }
  return 0;
}

/* Request-only assistant prefix the model continues (DeepSeek beta). */
void agent_push_prefix(req_msgs_t *r, const char *text) {
  cst_message_t *m = &r->msgs[r->n++];
  memset(m, 0, sizeof(*m));
  m->role = CST_ROLE_ASSISTANT;
  m->content = agent_req_own(r, strdup(text ? text : ""));
  m->prefix = 1;
  r->ntail++;
}

/* --- prefix cache bookkeeping -------------------------------------------- */

uint64_t agent_hash_str(uint64_t h, const char *s) {
  h = cst_fnv1a64(h, s ? s : "", s ? strlen(s) : 0);
  return cst_fnv1a64(h, "\x1f", 1);
}

uint64_t agent_msg_hash(const cst_message_t *m, int with_reasoning) {
  uint64_t h = cst_fnv1a64(CST_FNV_INIT, &m->role, sizeof(m->role));
  h = agent_hash_str(h, m->content);
  h = agent_hash_str(h, m->tool_call_id);
  h = agent_hash_str(h, m->tool_calls_json);
  if (with_reasoning)
    h = agent_hash_str(h, m->reasoning);
  for (int i = 0; i < m->nattach; i++)
    h = agent_hash_str(h, m->attach[i].id);
  return h;
}

/* Compare this request with the previous one: t->prefix_break is the first
 * message that differs (-1: the request only appends; -2: no previous
 * request to compare with). */
void agent_check_prefix(cst_agent_t *a, turn_t *t, const req_msgs_t *r,
                         const char *tools_json) {
  int n = r->n - r->ntail;
  uint64_t th = agent_hash_str(CST_FNV_INIT, tools_json);
  int brk = -1;
  const char *why = NULL;
  if (a->nprev == 0) {
    brk = -2;
  } else if (strcmp(a->prev_model, a->cfg.model) != 0) {
    brk = 0;
    why = "model";
  } else if (th != a->prev_tools) {
    brk = 0;
    why = "tools";
  }
  if (n > a->capprev) {
    uint64_t *nh = realloc(a->prev_hash, (size_t)n * sizeof(*nh));
    if (!nh) {
      a->nprev = 0;
      t->prefix_break = -2;
      return;
    }
    a->prev_hash = nh;
    a->capprev = n;
  }
  for (int i = 0; i < n; i++) {
    uint64_t h = agent_msg_hash(&r->msgs[i], a->caps.reasoning_passback);
    if (brk == -1 && i < a->nprev && h != a->prev_hash[i]) {
      brk = i;
      why = i == 0 ? "system" : "history";
    }
    a->prev_hash[i] = h;
  }
  if (brk == -1 && n < a->nprev) {
    brk = n;
    why = "shrunk";
  }
  if (brk >= 0 && a->rebased)
    why = "rebase";
  a->rebased = 0;
  a->nprev = n;
  a->prev_tools = th;
  snprintf(a->prev_model, sizeof(a->prev_model), "%s", a->cfg.model);
  t->prefix_break = brk;
  t->prefix_reason = why;
}

int agent_images_blocked(const cst_agent_t *a) {
  return a->caps.vision == 0 ||
         (a->images_off && strcmp(a->images_off_model, a->cfg.model) == 0);
}

int agent_msgs_have_images(const req_msgs_t *r) {
  for (int i = 0; i < r->n; i++)
    if (r->msgs[i].nattach > 0)
      return 1;
  return 0;
}

uint64_t agent_tools_sig(const cst_agent_t *a) {
  const cst_agent_config_t *c = &a->cfg;
  uint64_t h = agent_hash_str(CST_FNV_INIT, c->tools_off);
  h = agent_hash_str(h, c->tools_only);
  h = cst_fnv1a64(h, &c->read_only, sizeof(c->read_only));
  h = cst_fnv1a64(h, &c->read_only_shell, sizeof(c->read_only_shell));
  h = cst_fnv1a64(h, &c->depth, sizeof(c->depth));
  h = cst_fnv1a64(h, &c->orchestrate, sizeof(c->orchestrate));
  int blind = agent_images_blocked(a);
  h = cst_fnv1a64(h, &blind, sizeof(blind));
  h = cst_fnv1a64(h, &c->tool_profile, sizeof(c->tool_profile));
  /* Include registered tool schemas (built-in + external/MCP) so an MCP
   * server that finishes connecting after the initial wait becomes callable
   * on the next step instead of staying invisible for the whole session. */
  int nt = cst_tool_count();
  h = cst_fnv1a64(h, &nt, sizeof(nt));
  for (int i = 0; i < nt; i++) {
    const cst_tool_def_t *d = cst_tool_at(i);
    if (!d || !d->name)
      continue;
    h = agent_hash_str(h, d->name);
    if (d->schema_json)
      h = agent_hash_str(h, d->schema_json);
  }
  return h;
}

/* tools[] as sent, frozen while tool settings and the registered tool set
 * stay unchanged. A late-connecting MCP server changes the signature once
 * and triggers a controlled one-time prefix rebuild. */
const char *agent_tools_json(cst_agent_t *a) {
  uint64_t sig = agent_tools_sig(a);
  if (a->tools_json && sig == a->tools_sig)
    return a->tools_json;
  if (!a->tools_json) {
    const char *e = hermit_getenv("MCP_WAIT_MS");
    cst_mcp_wait_ready(e && atoi(e) >= 0 ? atoi(e) : 3000);
  }
  cst_agent_config_t c = a->cfg;
  if (agent_images_blocked(a)) /* a model that cannot see gets no view_image */
    cst_tool_set_disabled(&c, "view_image", 1);
  cJSON *arr = cst_tools_schema_cfg(&c);
  char *s = arr ? cJSON_PrintUnformatted(arr) : NULL;
  cJSON_Delete(arr);
  if (!s)
    return a->tools_json;
  free(a->tools_json);
  a->tools_json = s;
  a->tools_sig = sig;
  return s;
}

void agent_reset_prefix_state(cst_agent_t *a) {
  free(a->tools_json);
  a->tools_json = NULL;
  a->win_start = 0;
  a->rebased = 1;
}

/* "https://api.deepseek.com/v1" -> "https://api.deepseek.com/beta" */
void agent_beta_base(const char *base, char *out, size_t n) {
  size_t l = strlen(base);
  while (l && base[l - 1] == '/')
    l--;
  if (l >= 3 && strncmp(base + l - 3, "/v1", 3) == 0)
    l -= 3;
  else if (l >= 5 && strncmp(base + l - 5, "/beta", 5) == 0)
    l -= 5;
  snprintf(out, n, "%.*s/beta", (int)l, base);
}

void agent_fill_request(cst_agent_t *a, cst_llm_request_t *req,
                         const req_msgs_t *rm, cst_protocol_t proto) {
  memset(req, 0, sizeof(*req));
  cst_model_caps(a->cfg.provider, a->cfg.api_base, a->cfg.model, &a->caps);
  req->api_base = a->cfg.api_base;
  req->api_key = a->cfg.api_key;
  req->model = a->cfg.model;
  {
    const cst_provider_t *prov =
        a->cfg.provider[0] ? cst_provider_find(a->cfg.provider) : NULL;
    req->proto_style =
        prov ? (int)cst_provider_proto_style(prov) : CST_PROTO_OPENAI_COMPAT;
  }
  req->request_gate = a->cfg.request_gate;
  req->request_gate_ud = a->cfg.request_gate_ud;
  req->reasoning_effort = cst_effort_wire(
      a->cfg.provider, a->cfg.model,
      a->hook_effort[0] ? a->hook_effort : a->cfg.effort);
  /* A level this model already refused: ask for the deepest one it does
   * take instead of spending a 400 on every step of the turn. */
  if (a->effort_high_only && req->reasoning_effort &&
      strcmp(req->reasoning_effort, "xhigh") == 0 &&
      strcmp(a->effort_high_model, a->cfg.model) == 0)
    req->reasoning_effort = "high";
  /* Chat Completions unless the model asks for the Responses wire (the
   * registry says so, or a 400 taught this agent). */
  int learned = a->api_style_off == CST_API_RESPONSES &&
                strcmp(a->api_style_model, a->cfg.model) == 0;
  req->api_style = learned ? CST_API_RESPONSES : a->caps.api_style;
  req->msgs = rm->msgs;
  req->nmsgs = rm->n;
  req->session_path = cst_session_path(a->session);
  req->cancel_flag = &a->cancel;
  req->tool_out_cap = a->cfg.tool_out_cap;
  req->temperature = a->cfg.temperature;
  req->top_p = a->cfg.top_p;
  req->max_tokens = a->cap_tokens;
  if (cst_protocol_is_native(proto)) {
    req->enable_tools = 1;
    req->tool_cfg = &a->cfg;
    req->tools_json = agent_tools_json(a);
  }
  req->send_reasoning = a->caps.reasoning_passback;
  req->images_off = agent_images_blocked(a);
  if (!a->hints_off) {
    req->cache_style = a->caps.cache_style;
    cst_agent_session_id(a, a->cache_key, sizeof(a->cache_key));
    req->cache_key = a->cache_key;
    if (a->cfg.cache_namespace[0]) {
      uint64_t h = agent_hash_str(CST_FNV_INIT, a->cfg.cache_namespace);
      if (rm->n && rm->msgs[0].role == CST_ROLE_SYSTEM)
        h = agent_hash_str(h, rm->msgs[0].content ? rm->msgs[0].content : "");
      h = agent_hash_str(h, req->tools_json ? req->tools_json : "");
      snprintf(a->cache_key, sizeof(a->cache_key), "worker-%016llx",
               (unsigned long long)h);
      req->cache_key = a->cache_key;
    }
    req->cache_ttl = hermit_getenv("CACHE_TTL");
  }
}

/* Count one response into the session and turn totals; returns its cost,
 * or -1 when the model has no known price. */
double agent_account(cst_agent_t *a, const cst_llm_stats_t *st) {
  if (st->prompt_tokens <= 0 && st->completion_tokens <= 0)
    return -1;
  cst_price_t p;
  int priced = cst_model_price(a->cfg.model, &p) == 0;
  double c = priced ? cst_price_cost(&p, st->cache_miss_tokens,
                                     st->cached_tokens, st->cache_write_tokens,
                                     st->completion_tokens, time(NULL))
                    : -1;
  cst_usage_t *us[2] = {&a->usage, &a->turn_usage};
  for (int i = 0; i < 2; i++) {
    cst_usage_t *u = us[i];
    if (u->requests == 0) {
      u->priced = 1;
      snprintf(u->currency, sizeof(u->currency), "%s",
               priced ? p.currency : "");
    }
    u->requests++;
    u->cache_known_requests += st->cache_reported;
    u->prompt += st->prompt_tokens;
    u->cached += st->cached_tokens;
    u->miss += st->cache_miss_tokens;
    u->write += st->cache_write_tokens;
    u->out += st->completion_tokens;
    if (priced && strcmp(u->currency, p.currency) == 0)
      u->cost += c;
    else
      u->priced = 0;
  }
  return c;
}

void cst_agent_usage(const cst_agent_t *a, cst_usage_t *session,
                     cst_usage_t *turn) {
  if (session)
    memset(session, 0, sizeof(*session));
  if (turn)
    memset(turn, 0, sizeof(*turn));
  if (!a)
    return;
  if (session)
    *session = a->usage;
  if (turn)
    *turn = a->turn_usage;
}
