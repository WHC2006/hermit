/* Trajectory projection: a read-only, deterministic view of a session.
 *
 * Inputs are the append-only transcript (session.jsonl) and the optional
 * experiment metrics log (.agent/metrics/<id>.jsonl). The projection never
 * modifies either file and never invents timing: fields without a source are
 * emitted as JSON null so the UI can leave them blank. */
#include "cst_trajectory.h"

#include "cJSON.h"
#include "cst_attach.h"
#include "cst_util.h"
#include "os_compat.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  int turn, step;
  int has_started, has_ended, has_duration, has_ttft, has_ok, has_cost;
  double started_at, ended_at, duration_ms, ttft_ms, cost;
  long prompt, completion, cached, cache_miss, reasoning;
  char model[128], protocol[32], finish_reason[32], error[256];
} step_info_t;

typedef struct {
  int turn, step;
  char id[CTL_MAX_ID];
  char name[CTL_MAX_NAME];
  char status[32];
  int exit_code;
  int has_duration, has_exec_start;
  double duration_ms, exec_start_rel_ms;
} call_info_t;

typedef struct {
  int turn;
  int has_started, has_ended, has_duration, has_ok;
  double started_at, ended_at, duration_ms;
  int rc;
  char error[256];
} turn_info_t;

typedef struct {
  int turn;
  cJSON *obj;
} turn_slot_t;

typedef struct {
  char id[CTL_MAX_ID];
  cJSON *rec;
} pending_tool_t;

typedef struct {
  step_info_t *steps;
  int nsteps, capsteps;
  call_info_t *calls;
  int ncalls, capcalls;
  turn_info_t *turns;
  int nturns, capturns;
  turn_slot_t *slots;
  int nslots, capslots;
  pending_tool_t *pending;
  int npending, cappending;
} traj_t;

static int jint(const cJSON *o, const char *key, int *out) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
  if (!cJSON_IsNumber(v))
    return 0;
  *out = (int)v->valuedouble;
  return 1;
}

static int jnum(const cJSON *o, const char *key, double *out) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
  if (!cJSON_IsNumber(v))
    return 0;
  *out = v->valuedouble;
  return 1;
}

static const char *jstr(const cJSON *o, const char *key) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
  return cJSON_IsString(v) ? v->valuestring : NULL;
}

static void copy_str(char *dst, size_t n, const char *src) {
  if (!dst || !n)
    return;
  snprintf(dst, n, "%s", src ? src : "");
}

static step_info_t *step_find(traj_t *tr, int turn, int step) {
  for (int i = 0; i < tr->nsteps; i++)
    if (tr->steps[i].turn == turn && tr->steps[i].step == step)
      return &tr->steps[i];
  return NULL;
}

static step_info_t *step_get(traj_t *tr, int turn, int step) {
  step_info_t *s = step_find(tr, turn, step);
  if (s)
    return s;
  if (tr->nsteps == tr->capsteps) {
    int nc = tr->capsteps ? tr->capsteps * 2 : 8;
    step_info_t *nv = realloc(tr->steps, (size_t)nc * sizeof(*nv));
    if (!nv)
      return NULL;
    tr->steps = nv;
    tr->capsteps = nc;
  }
  s = &tr->steps[tr->nsteps++];
  memset(s, 0, sizeof(*s));
  s->turn = turn;
  s->step = step;
  return s;
}

static const step_info_t *step_const(const traj_t *tr, int turn, int step) {
  for (int i = 0; i < tr->nsteps; i++)
    if (tr->steps[i].turn == turn && tr->steps[i].step == step)
      return &tr->steps[i];
  return NULL;
}

static call_info_t *call_get(traj_t *tr, int turn, int step, const char *id) {
  for (int i = 0; i < tr->ncalls; i++) {
    call_info_t *c = &tr->calls[i];
    if (c->turn == turn && c->step == step &&
        strcmp(c->id, id ? id : "") == 0)
      return c;
  }
  if (tr->ncalls == tr->capcalls) {
    int nc = tr->capcalls ? tr->capcalls * 2 : 16;
    call_info_t *nv = realloc(tr->calls, (size_t)nc * sizeof(*nv));
    if (!nv)
      return NULL;
    tr->calls = nv;
    tr->capcalls = nc;
  }
  call_info_t *c = &tr->calls[tr->ncalls++];
  memset(c, 0, sizeof(*c));
  c->turn = turn;
  c->step = step;
  copy_str(c->id, sizeof(c->id), id);
  return c;
}

static call_info_t *call_find(const traj_t *tr, int turn, int step,
                              const char *id) {
  for (int i = 0; i < tr->ncalls; i++) {
    call_info_t *c = &tr->calls[i];
    if ((!id || !id[0] || strcmp(c->id, id) == 0) &&
        (turn < 0 || (c->turn == turn && c->step == step)))
      return c;
  }
  return NULL;
}

static turn_info_t *turn_info_find(traj_t *tr, int turn, int create) {
  for (int i = 0; i < tr->nturns; i++)
    if (tr->turns[i].turn == turn)
      return &tr->turns[i];
  if (!create)
    return NULL;
  if (tr->nturns == tr->capturns) {
    int nc = tr->capturns ? tr->capturns * 2 : 8;
    turn_info_t *nv = realloc(tr->turns, (size_t)nc * sizeof(*nv));
    if (!nv)
      return NULL;
    tr->turns = nv;
    tr->capturns = nc;
  }
  turn_info_t *t = &tr->turns[tr->nturns++];
  memset(t, 0, sizeof(*t));
  t->turn = turn;
  return t;
}

static cJSON *traj_turn(traj_t *tr, int turn) {
  for (int i = 0; i < tr->nslots; i++)
    if (tr->slots[i].turn == turn)
      return tr->slots[i].obj;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  cJSON_AddNumberToObject(o, "turn", turn);
  cJSON_AddArrayToObject(o, "records");
  if (tr->nslots == tr->capslots) {
    int nc = tr->capslots ? tr->capslots * 2 : 8;
    turn_slot_t *nv = realloc(tr->slots, (size_t)nc * sizeof(*nv));
    if (!nv) {
      cJSON_Delete(o);
      return NULL;
    }
    tr->slots = nv;
    tr->capslots = nc;
  }
  tr->slots[tr->nslots].turn = turn;
  tr->slots[tr->nslots].obj = o;
  tr->nslots++;
  return o;
}

static cJSON *record_add(traj_t *tr, int turn, int step, const char *id,
                         const char *kind) {
  cJSON *t = traj_turn(tr, turn);
  if (!t)
    return NULL;
  cJSON *recs = cJSON_GetObjectItemCaseSensitive(t, "records");
  if (!recs)
    return NULL;
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  cJSON_AddStringToObject(o, "id", id);
  cJSON_AddStringToObject(o, "kind", kind);
  cJSON_AddNumberToObject(o, "turn", turn);
  cJSON_AddNumberToObject(o, "step", step);
  cJSON_AddItemToArray(recs, o);
  return o;
}

static cJSON *attachments_json(const cst_message_t *m) {
  if (m && m->nattach > 0 && m->attach) {
    char *js = cst_attachments_to_json(m->attach, m->nattach);
    if (js) {
      cJSON *arr = cJSON_Parse(js);
      free(js);
      if (cJSON_IsArray(arr))
        return arr;
      cJSON_Delete(arr);
    }
  }
  return cJSON_CreateArray();
}

static cJSON *usage_json(const step_info_t *st) {
  cJSON *u = cJSON_CreateObject();
  if (!u)
    return NULL;
  if (!st) {
    cJSON_AddNullToObject(u, "prompt");
    cJSON_AddNullToObject(u, "completion");
    cJSON_AddNullToObject(u, "cached");
    cJSON_AddNullToObject(u, "cache_miss");
    cJSON_AddNullToObject(u, "reasoning");
    cJSON_AddNullToObject(u, "cost");
    return u;
  }
  cJSON_AddNumberToObject(u, "prompt", (double)st->prompt);
  cJSON_AddNumberToObject(u, "completion", (double)st->completion);
  cJSON_AddNumberToObject(u, "cached", (double)st->cached);
  cJSON_AddNumberToObject(u, "cache_miss", (double)st->cache_miss);
  cJSON_AddNumberToObject(u, "reasoning", (double)st->reasoning);
  if (st->has_cost)
    cJSON_AddNumberToObject(u, "cost", st->cost);
  else
    cJSON_AddNullToObject(u, "cost");
  return u;
}

static void add_num_or_null(cJSON *o, const char *key, int has, double v) {
  if (has)
    cJSON_AddNumberToObject(o, key, v);
  else
    cJSON_AddNullToObject(o, key);
}

/* Request timing/usage shared by reasoning + assistant records of one step. */
static void attach_step_fields(cJSON *rec, const step_info_t *st) {
  if (!st) {
    add_num_or_null(rec, "started_at", 0, 0);
    add_num_or_null(rec, "ended_at", 0, 0);
    add_num_or_null(rec, "duration_ms", 0, 0);
    add_num_or_null(rec, "ttft_ms", 0, 0);
    cJSON_AddNullToObject(rec, "model");
    cJSON_AddNullToObject(rec, "usage");
    return;
  }
  add_num_or_null(rec, "started_at", st->has_started, st->started_at);
  add_num_or_null(rec, "ended_at", st->has_ended, st->ended_at);
  add_num_or_null(rec, "duration_ms", st->has_duration, st->duration_ms);
  add_num_or_null(rec, "ttft_ms", st->has_ttft, st->ttft_ms);
  if (st->model[0])
    cJSON_AddStringToObject(rec, "model", st->model);
  else
    cJSON_AddNullToObject(rec, "model");
  cJSON *u = usage_json(st);
  if (u)
    cJSON_AddItemToObject(rec, "usage", u);
}

static void add_ts(cJSON *rec, int has_ts, double ts) {
  add_num_or_null(rec, "ts", has_ts, ts);
}

static pending_tool_t *pending_add(traj_t *tr, const char *id, cJSON *rec) {
  if (tr->npending == tr->cappending) {
    int nc = tr->cappending ? tr->cappending * 2 : 8;
    pending_tool_t *nv = realloc(tr->pending, (size_t)nc * sizeof(*nv));
    if (!nv)
      return NULL;
    tr->pending = nv;
    tr->cappending = nc;
  }
  pending_tool_t *p = &tr->pending[tr->npending++];
  copy_str(p->id, sizeof(p->id), id);
  p->rec = rec;
  return p;
}

static pending_tool_t *pending_find(traj_t *tr, const char *id) {
  if (!id || !id[0])
    return NULL;
  for (int i = tr->npending - 1; i >= 0; i--)
    if (tr->pending[i].id[0] && strcmp(tr->pending[i].id, id) == 0)
      return &tr->pending[i];
  return NULL;
}

/* Body and exit code of a stored tool result: "[tool NAME id=ID exit=N]\n"
 * (native) or "result ID exit=N LEN\n...\nend" (text protocols). */
static void tool_result_view(const char *s, const char **body, size_t *len,
                             int *exit_code, int *framed_out) {
  size_t n = strlen(s ? s : "");
  *exit_code = 0;
  int framed = s && strncmp(s, "result ", 7) == 0;
  *framed_out = framed;
  if (s && (framed || strncmp(s, "[tool ", 6) == 0)) {
    const char *nl = strchr(s, '\n');
    const char *ex = strstr(s, " exit=");
    if (ex && (!nl || ex < nl))
      *exit_code = atoi(ex + 6);
    if (nl) {
      n -= (size_t)(nl + 1 - s);
      s = nl + 1;
    } else {
      n = 0;
      if (body)
        *body = s ? s + strlen(s) : "";
      if (len)
        *len = 0;
      return;
    }
    if (framed && n >= 4 && strcmp(s + n - 4, "\nend") == 0)
      n -= 4;
    else if (framed && n == 3 && strcmp(s, "end") == 0)
      n = 0;
  }
  *body = s ? s : "";
  *len = n;
}

static void tool_set_result(cJSON *rec, const cst_message_t *m,
                            const traj_t *tr) {
  const char *body = "";
  size_t blen = 0;
  int exit_code = 0;
  int framed = 0;
  tool_result_view(m->content ? m->content : "", &body, &blen, &exit_code,
                   &framed);
  (void)framed;
  char *out = malloc(blen + 1);
  if (out) {
    memcpy(out, body, blen);
    out[blen] = 0;
    cJSON_DeleteItemFromObjectCaseSensitive(rec, "result");
    cJSON_AddStringToObject(rec, "result", out);
    free(out);
  }
  cJSON_DeleteItemFromObjectCaseSensitive(rec, "exit");
  cJSON_AddNumberToObject(rec, "exit", exit_code);
  int bad = exit_code != 0;
  cJSON_DeleteItemFromObjectCaseSensitive(rec, "error");
  cJSON_AddBoolToObject(rec, "error", bad);
  cJSON_DeleteItemFromObjectCaseSensitive(rec, "status");
  cJSON_AddStringToObject(rec, "status", bad ? "error" : "done");
  cJSON_DeleteItemFromObjectCaseSensitive(rec, "truncated");
  cJSON_AddBoolToObject(rec, "truncated", 0);
  if (m->nattach > 0) {
    cJSON_DeleteItemFromObjectCaseSensitive(rec, "attachments");
    cJSON *arr = attachments_json(m);
    if (arr)
      cJSON_AddItemToObject(rec, "attachments", arr);
  }
  (void)tr;
}

/* Parse the metrics log into step/call/turn lookup tables. Missing file is
 * fine: the projection still has every transcript record, without timings. */
static void read_metrics(traj_t *tr, const char *path) {
  if (!path || !path[0])
    return;
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return;
  char *line = NULL;
  size_t cap = 0;
  long long got;
  while ((got = os_getline(&line, &cap, fp)) > 0) {
    while (got > 0 && (line[got - 1] == '\n' || line[got - 1] == '\r'))
      line[--got] = 0;
    cJSON *o = line[0] ? cJSON_Parse(line) : NULL;
    if (!cJSON_IsObject(o)) {
      cJSON_Delete(o);
      continue;
    }
    const char *type = jstr(o, "type");
    if (type && strcmp(type, "step") == 0) {
      int turn = 0, step = 0;
      jint(o, "turn", &turn);
      jint(o, "step", &step);
      step_info_t *s = step_get(tr, turn, step);
      if (s) {
        double v = 0;
        if (jnum(o, "started_at", &v)) {
          if (!s->has_started || v < s->started_at)
            s->started_at = v;
          s->has_started = 1;
        }
        if (jnum(o, "ended_at", &v)) {
          if (!s->has_ended || v > s->ended_at)
            s->ended_at = v;
          s->has_ended = 1;
        }
        int has_dur = 0;
        double dur = 0;
        if (jnum(o, "duration_ms", &v)) {
          has_dur = 1;
          dur = v;
        } else if (jnum(o, "t_stream_end", &v) && v >= 0) {
          has_dur = 1;
          dur = v;
        }
        if (has_dur && (!s->has_duration || dur > s->duration_ms)) {
          s->duration_ms = dur;
          s->has_duration = 1;
        }
        if (jnum(o, "ttft_ms", &v) && v >= 0) {
          if (!s->has_ttft) {
            s->ttft_ms = v;
            s->has_ttft = 1;
          }
        } else if (jnum(o, "t_first_byte", &v) && v >= 0 && !s->has_ttft) {
          s->ttft_ms = v;
          s->has_ttft = 1;
        }
        const char *sk;
        if (jnum(o, "prompt_tokens", &v))
          s->prompt += (long)v;
        if (jnum(o, "completion_tokens", &v))
          s->completion += (long)v;
        if (jnum(o, "cached_tokens", &v))
          s->cached += (long)v;
        if (jnum(o, "cache_miss_tokens", &v))
          s->cache_miss += (long)v;
        if (jnum(o, "reasoning_tokens", &v))
          s->reasoning += (long)v;
        if (jnum(o, "cost", &v)) {
          s->cost += v;
          s->has_cost = 1;
        }
        if ((sk = jstr(o, "model")) != NULL)
          copy_str(s->model, sizeof(s->model), sk);
        if ((sk = jstr(o, "protocol")) != NULL)
          copy_str(s->protocol, sizeof(s->protocol), sk);
        if ((sk = jstr(o, "finish_reason")) != NULL)
          copy_str(s->finish_reason, sizeof(s->finish_reason), sk);
        if ((sk = jstr(o, "error")) != NULL)
          copy_str(s->error, sizeof(s->error), sk);
        const cJSON *ok = cJSON_GetObjectItemCaseSensitive(o, "ok");
        if (cJSON_IsBool(ok)) {
          s->has_ok = 1;
          s->has_ok = cJSON_IsTrue(ok) ? 1 : -1;
        }
      }
    } else if (type && strcmp(type, "call") == 0) {
      int turn = 0, step = 0;
      jint(o, "turn", &turn);
      jint(o, "step", &step);
      const char *id = jstr(o, "id");
      call_info_t *c = call_get(tr, turn, step, id ? id : "");
      if (c) {
        const char *sk;
        if ((sk = jstr(o, "name")) != NULL)
          copy_str(c->name, sizeof(c->name), sk);
        if ((sk = jstr(o, "status")) != NULL)
          copy_str(c->status, sizeof(c->status), sk);
        int iv;
        if (jint(o, "exit", &iv))
          c->exit_code = iv;
        double v = 0;
        if (jnum(o, "duration_ms", &v)) {
          c->duration_ms = v;
          c->has_duration = 1;
        } else {
          double a = 0, b = 0;
          if (jnum(o, "t_exec_start", &a) && jnum(o, "t_exec_end", &b) &&
              a >= 0 && b >= a) {
            c->duration_ms = b - a;
            c->has_duration = 1;
          }
        }
        if (jnum(o, "t_exec_start", &v) && v >= 0) {
          c->exec_start_rel_ms = v;
          c->has_exec_start = 1;
        }
      }
    } else if (type && strcmp(type, "turn") == 0) {
      int turn = 0;
      jint(o, "turn", &turn);
      turn_info_t *t = turn_info_find(tr, turn, 1);
      if (t) {
        double v = 0;
        if (jnum(o, "started_at", &v)) {
          t->started_at = v;
          t->has_started = 1;
        }
        if (jnum(o, "ended_at", &v)) {
          t->ended_at = v;
          t->has_ended = 1;
        }
        if (jnum(o, "duration_ms", &v)) {
          t->duration_ms = v;
          t->has_duration = 1;
        } else if (jnum(o, "t_total", &v) && v >= 0) {
          t->duration_ms = v;
          t->has_duration = 1;
        }
        int rc = 0;
        if (jint(o, "rc", &rc)) {
          t->rc = rc;
          t->has_ok = 1;
        }
        const char *er = jstr(o, "error");
        if (er)
          copy_str(t->error, sizeof(t->error), er);
      }
    }
    cJSON_Delete(o);
  }
  free(line);
  fclose(fp);
}

static void add_tool_call_record(traj_t *tr, int turn, int step,
                                 const char *call_id, const char *name,
                                 const char *argstr, int has_ts, double ts,
                                 int msg_idx, int j) {
  char rec_id[CTL_MAX_ID + 32];
  if (call_id && call_id[0])
    snprintf(rec_id, sizeof(rec_id), "tool:%s", call_id);
  else
    snprintf(rec_id, sizeof(rec_id), "tool:msg:%d:%d", msg_idx, j);
  cJSON *rec = record_add(tr, turn, step, rec_id, "tool");
  if (!rec)
    return;
  cJSON_AddStringToObject(rec, "call_id", call_id ? call_id : "");
  cJSON_AddStringToObject(rec, "name", name ? name : "tool");
  cJSON_AddStringToObject(rec, "status", "pending");
  cJSON_AddBoolToObject(rec, "error", 0);
  cJSON_AddBoolToObject(rec, "truncated", 0);
  cJSON_AddNullToObject(rec, "exit");
  cJSON_AddNullToObject(rec, "result");
  if (argstr) {
    cJSON_AddStringToObject(rec, "args_raw", argstr);
    cJSON *parsed = argstr[0] ? cJSON_Parse(argstr) : NULL;
    if (cJSON_IsObject(parsed) || cJSON_IsArray(parsed))
      cJSON_AddItemToObject(rec, "args", parsed);
    else {
      cJSON_Delete(parsed);
      cJSON_AddNullToObject(rec, "args");
    }
  } else {
    cJSON_AddNullToObject(rec, "args");
  }
  add_ts(rec, has_ts, ts);
  add_num_or_null(rec, "started_at", 0, 0);
  add_num_or_null(rec, "ended_at", 0, 0);
  add_num_or_null(rec, "duration_ms", 0, 0);
  cJSON_AddItemToObject(rec, "attachments", cJSON_CreateArray());
  if (call_id && call_id[0])
    pending_add(tr, call_id, rec);
}

/* Apply call-level timing from metrics (call start relative to step start). */
static void apply_call_timing(cJSON *rec, const traj_t *tr, int turn, int step,
                              const char *call_id) {
  const call_info_t *ci = call_find(tr, turn, step, call_id);
  if (!ci)
    return;
  const step_info_t *si = step_const(tr, turn, step);
  double duration = 0;
  int has_duration = ci->has_duration;
  if (has_duration)
    duration = ci->duration_ms;
  double started_at = 0;
  int has_started = 0;
  if (ci->has_exec_start && si && si->has_started) {
    started_at = si->started_at + ci->exec_start_rel_ms;
    has_started = 1;
  }
  if (has_duration) {
    cJSON_DeleteItemFromObjectCaseSensitive(rec, "duration_ms");
    cJSON_AddNumberToObject(rec, "duration_ms", duration);
  }
  if (has_started) {
    cJSON_DeleteItemFromObjectCaseSensitive(rec, "started_at");
    cJSON_AddNumberToObject(rec, "started_at", started_at);
  }
  if (ci->status[0] && strcmp(ci->status, "ok") != 0) {
    cJSON_DeleteItemFromObjectCaseSensitive(rec, "error");
    cJSON_AddBoolToObject(rec, "error", 1);
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(rec, "status");
    if (!cJSON_IsString(st) || strcmp(st->valuestring, "pending") == 0) {
      cJSON_DeleteItemFromObjectCaseSensitive(rec, "status");
      cJSON_AddStringToObject(rec, "status", "error");
    }
  }
}

static const char *COMPACT_HEAD = "[session compacted";

static void project_messages(traj_t *tr, cst_session_t *s, const cJSON *root) {
  (void)root;
  int cur_turn = 0, cur_step = 0, next_step = 0;
  cst_session_lock(s);
  int n = cst_session_count(s);
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (!m || m->role == CST_ROLE_SYSTEM)
      continue;
    cJSON *mo = (m->meta_json && m->meta_json[0]) ? cJSON_Parse(m->meta_json)
                                                  : NULL;
    char mkbuf[64];
    mkbuf[0] = '\0';
    if (mo) {
      const char *k = jstr(mo, "kind");
      if (k)
        snprintf(mkbuf, sizeof(mkbuf), "%s", k);
    }
    const char *mk = mkbuf[0] ? mkbuf : NULL;
    int m_turn = 0, m_step = 0, has_turn = 0, has_step = 0;
    double m_ts = 0;
    int has_ts = mo ? jnum(mo, "ts", &m_ts) : 0;
    if (mo) {
      has_turn = jint(mo, "turn", &m_turn);
      has_step = jint(mo, "step", &m_step);
    }
    cJSON_Delete(mo);
    mo = NULL;

    int is_tool_result =
        cst_message_is_tool_result(m) || (mk && strcmp(mk, "tool_result") == 0);
    if (is_tool_result) {
      const char *call_id = m->tool_call_id;
      int turn = has_turn ? m_turn : cur_turn;
      int step = has_step ? m_step : cur_step;
      pending_tool_t *p = pending_find(tr, call_id);
      char rec_id[CTL_MAX_ID + 32];
      cJSON *rec = p ? p->rec : NULL;
      if (rec) {
        turn = 0;
        step = 0;
      }
      if (!rec) {
        if (call_id && call_id[0])
          snprintf(rec_id, sizeof(rec_id), "tool:%s", call_id);
        else
          snprintf(rec_id, sizeof(rec_id), "tool:msg:%d", i);
        rec = record_add(tr, turn, step, rec_id, "tool");
        if (rec) {
          cJSON_AddStringToObject(rec, "call_id", call_id ? call_id : "");
          cJSON_AddStringToObject(
              rec, "name", m->tool_name[0] ? m->tool_name : "tool");
          cJSON_AddNullToObject(rec, "args");
          add_ts(rec, has_ts, m_ts);
          add_num_or_null(rec, "started_at", 0, 0);
          add_num_or_null(rec, "ended_at", 0, 0);
          add_num_or_null(rec, "duration_ms", 0, 0);
          cJSON_AddItemToObject(rec, "attachments", cJSON_CreateArray());
        }
      }
      if (rec) {
        int rturn = 0, rstep = 0;
        const cJSON *rt = cJSON_GetObjectItemCaseSensitive(rec, "turn");
        const cJSON *rs = cJSON_GetObjectItemCaseSensitive(rec, "step");
        if (cJSON_IsNumber(rt))
          rturn = (int)rt->valuedouble;
        if (cJSON_IsNumber(rs))
          rstep = (int)rs->valuedouble;
        tool_set_result(rec, m, tr);
        apply_call_timing(rec, tr, rturn, rstep, call_id);
        if (has_ts) {
          cJSON_DeleteItemFromObjectCaseSensitive(rec, "ended_at");
          cJSON_AddNumberToObject(rec, "ended_at", m_ts);
        }
        const cJSON *dur = cJSON_GetObjectItemCaseSensitive(rec, "duration_ms");
        const cJSON *sa = cJSON_GetObjectItemCaseSensitive(rec, "started_at");
        if (cJSON_IsNumber(dur) && !cJSON_IsNumber(sa) && has_ts) {
          cJSON_DeleteItemFromObjectCaseSensitive(rec, "started_at");
          cJSON_AddNumberToObject(rec, "started_at",
                                  m_ts - dur->valuedouble);
        }
        if (p)
          p->rec = NULL;
      }
      continue;
    }

    if (m->role == CST_ROLE_USER) {
      int is_summary =
          m->content &&
          strncmp(m->content, COMPACT_HEAD, strlen(COMPACT_HEAD)) == 0;
      if (!mk && !is_summary) {
        /* A plain prompt starts a new turn. */
        if (has_turn) {
          cur_turn = m_turn;
        } else {
          cur_turn++;
        }
        cur_step = has_step ? m_step : 0;
        next_step = cur_step + 1;
        char id[64];
        snprintf(id, sizeof(id), "msg:%d", i);
        cJSON *rec = record_add(tr, cur_turn, cur_step, id, "user");
        if (rec) {
          cJSON_AddStringToObject(rec, "text",
                                  m->content ? m->content : "");
          cJSON_AddStringToObject(rec, "status", "done");
          add_ts(rec, has_ts, m_ts);
          cJSON_AddItemToObject(rec, "attachments", attachments_json(m));
        }
        continue;
      }
      int turn = has_turn ? m_turn : cur_turn;
      int step = has_step ? m_step : cur_step;
      const char *kind = "note";
      int status_err = 0;
      if (is_summary || (mk && (strstr(mk, "compact") || strcmp(mk, "summary") == 0)))
        kind = "compacted";
      else if (mk && (strcmp(mk, "task_controls") == 0 ||
                      strcmp(mk, "job_completions") == 0 ||
                      strcmp(mk, "job_results") == 0 ||
                      strcmp(mk, "steering") == 0 ||
                      strcmp(mk, "context") == 0))
        kind = "context";
      else if (mk && strstr(mk, "error")) {
        kind = "error";
        status_err = 1;
      }
      char id[64];
      snprintf(id, sizeof(id), "msg:%d", i);
      cJSON *rec = record_add(tr, turn, step, id, kind);
      if (rec) {
        cJSON_AddStringToObject(rec, "text", m->content ? m->content : "");
        cJSON_AddStringToObject(rec, "status", status_err ? "error" : "done");
        if (mk)
          cJSON_AddStringToObject(rec, "note_kind", mk);
        add_ts(rec, has_ts, m_ts);
        cJSON_AddItemToObject(rec, "attachments", attachments_json(m));
      }
      continue;
    }

    if (m->role == CST_ROLE_ASSISTANT) {
      int turn = has_turn ? m_turn : (cur_turn ? cur_turn : 1);
      if (cur_turn == 0)
        cur_turn = turn;
      int step;
      if (has_step) {
        step = m_step;
        next_step = step + 1;
      } else {
        step = next_step;
        next_step++;
      }
      cur_step = step;
      const step_info_t *si = step_const(tr, turn, step);
      if (m->reasoning && m->reasoning[0]) {
        char id[64];
        snprintf(id, sizeof(id), "msg:%d:reasoning", i);
        cJSON *rec = record_add(tr, turn, step, id, "reasoning");
        if (rec) {
          cJSON_AddStringToObject(rec, "text", m->reasoning);
          cJSON_AddStringToObject(rec, "status", "done");
          add_ts(rec, has_ts, m_ts);
          attach_step_fields(rec, si);
          cJSON_AddItemToObject(rec, "attachments", cJSON_CreateArray());
        }
      }
      if (m->content && m->content[0]) {
        char id[64];
        snprintf(id, sizeof(id), "msg:%d", i);
        cJSON *rec = record_add(tr, turn, step, id, "assistant");
        if (rec) {
          cJSON_AddStringToObject(rec, "text", m->content);
          cJSON_AddStringToObject(rec, "status", "done");
          add_ts(rec, has_ts, m_ts);
          attach_step_fields(rec, si);
          cJSON_AddItemToObject(rec, "attachments", attachments_json(m));
        }
      }
      cJSON *tc = (m->tool_calls_json && m->tool_calls_json[0])
                      ? cJSON_Parse(m->tool_calls_json)
                      : NULL;
      if (cJSON_IsArray(tc)) {
        const cJSON *it;
        int j = 0;
        cJSON_ArrayForEach(it, tc) {
          const cJSON *idv = cJSON_GetObjectItemCaseSensitive(it, "id");
          const cJSON *fn = cJSON_GetObjectItemCaseSensitive(it, "function");
          const cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name")
                               : NULL;
          const cJSON *ar =
              fn ? cJSON_GetObjectItemCaseSensitive(fn, "arguments") : NULL;
          const char *cid = cJSON_IsString(idv) ? idv->valuestring : "";
          const char *name = cJSON_IsString(nm) ? nm->valuestring : "tool";
          const char *argstr = NULL;
          if (cJSON_IsString(ar))
            argstr = ar->valuestring;
          else if (ar) {
            char *s = cJSON_PrintUnformatted(ar);
            add_tool_call_record(tr, turn, step, cid, name, s, has_ts, m_ts, i,
                                 j);
            free(s);
            j++;
            continue;
          }
          add_tool_call_record(tr, turn, step, cid, name, argstr, has_ts, m_ts,
                               i, j);
          j++;
        }
      }
      cJSON_Delete(tc);
      continue;
    }
  }
  cst_session_unlock(s);
}

/* Merge session-derived turns with metrics turn summaries. */
static void finish_turns(traj_t *tr) {
  for (int i = 0; i < tr->nslots; i++) {
    cJSON *o = tr->slots[i].obj;
    const turn_info_t *ti = turn_info_find(tr, tr->slots[i].turn, 0);
    cJSON *recs = cJSON_GetObjectItemCaseSensitive(o, "records");
    int has_start = ti && ti->has_started;
    double started = has_start ? ti->started_at : 0;
    int has_end = ti && ti->has_ended;
    double ended = has_end ? ti->ended_at : 0;
    int has_dur = ti && ti->has_duration;
    double dur = has_dur ? ti->duration_ms : 0;
    if (!has_start && recs) {
      const cJSON *r;
      cJSON_ArrayForEach(r, recs) {
        double v = 0;
        if (jnum(r, "started_at", &v)) {
          if (!has_start || v < started) {
            started = v;
            has_start = 1;
          }
        } else if (jnum(r, "ts", &v)) {
          if (!has_start || v < started) {
            started = v;
            has_start = 1;
          }
        }
      }
    }
    if (!has_end && has_start && has_dur) {
      ended = started + dur;
      has_end = 1;
    }
    add_num_or_null(o, "started_at", has_start, started);
    add_num_or_null(o, "ended_at", has_end, ended);
    add_num_or_null(o, "duration_ms", has_dur, dur);
    if (ti && ti->has_ok)
      cJSON_AddBoolToObject(o, "ok", ti->rc == 0);
    else
      cJSON_AddNullToObject(o, "ok");
    if (ti && ti->error[0])
      cJSON_AddStringToObject(o, "error", ti->error);
    /* Tool records whose metrics timing exists but which never got a result
     * message (e.g. still running, or cancelled) still get their timing. */
    if (recs) {
      const cJSON *r;
      cJSON_ArrayForEach(r, recs) {
        const cJSON *kk = cJSON_GetObjectItemCaseSensitive(r, "kind");
        if (!cJSON_IsString(kk) || strcmp(kk->valuestring, "tool") != 0)
          continue;
        int rt = tr->slots[i].turn, rstep = 0;
        const cJSON *cid = cJSON_GetObjectItemCaseSensitive(r, "call_id");
        const cJSON *stepj = cJSON_GetObjectItemCaseSensitive(r, "step");
        if (cJSON_IsNumber(stepj))
          rstep = (int)stepj->valuedouble;
        if (cJSON_IsString(cid))
          apply_call_timing((cJSON *)r, tr, rt, rstep, cid->valuestring);
      }
    }
  }
}

/* Background jobs live in the task runtime's state file next to the
 * transcript (<session_path>.task-v2.json). They span turns, so they are
 * projected separately from the per-turn record list; no file means none. */
static int job_id_in_array(const cJSON *arr, const char *id) {
  const cJSON *it;
  cJSON_ArrayForEach(it, arr) {
    const char *x = jstr(it, "id");
    if (x && !strcmp(x, id))
      return 1;
  }
  return 0;
}

static cJSON *runtime_jobs_json(const char *session_path) {
  cJSON *arr = cJSON_CreateArray();
  if (!arr || !session_path || !session_path[0])
    return arr;
  char path[OS_PATH_MAX + 32];
  snprintf(path, sizeof(path), "%s.task-v2.json", session_path);
  FILE *f = fopen(path, "rb");
  if (!f)
    return arr;
  cst_buf_t b = {0};
  char chunk[8192];
  size_t n;
  while ((n = fread(chunk, 1, sizeof(chunk), f)) && b.len < 2 * 1024 * 1024)
    cst_buf_append(&b, chunk, n);
  fclose(f);
  cJSON *root = cJSON_Parse(b.buf ? b.buf : "");
  cst_buf_free(&b);
  if (!root)
    return arr;
  const cJSON *jobs = cJSON_GetObjectItemCaseSensitive(root, "jobs");
  const cJSON *history = cJSON_GetObjectItemCaseSensitive(root, "history");
  /* Project finished history first (survives hot-slot reuse and restarts),
   * then still-live slots that are not in history yet. */
  for (int pass = 0; pass < 2; pass++) {
    const cJSON *src = pass == 0 ? history : jobs;
    const cJSON *j;
    cJSON_ArrayForEach(j, src) {
      if (!cJSON_IsObject(j))
        continue;
      const char *jid = jstr(j, "job_id");
      if (!jid || !jid[0] || job_id_in_array(arr, jid))
        continue;
      cJSON *o = cJSON_CreateObject();
      if (!o)
        continue;
      cJSON_AddStringToObject(o, "id", jid);
      cJSON_AddStringToObject(o, "kind", jstr(j, "kind") ? jstr(j, "kind") : "job");
      cJSON_AddStringToObject(o, "status",
                              jstr(j, "status") ? jstr(j, "status") : "");
      if (jstr(j, "resource"))
        cJSON_AddStringToObject(o, "resource", jstr(j, "resource"));
      if (jstr(j, "summary"))
        cJSON_AddStringToObject(o, "summary", jstr(j, "summary"));
      if (jstr(j, "cancel_source"))
        cJSON_AddStringToObject(o, "cancel_source", jstr(j, "cancel_source"));
      if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "background")))
        cJSON_AddBoolToObject(o, "background", 1);
      if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "timed_out")))
        cJSON_AddBoolToObject(o, "timed_out", 1);
      const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, "exit_code");
      if (cJSON_IsNumber(v))
        cJSON_AddNumberToObject(o, "exit_code", v->valuedouble);
      else
        cJSON_AddNullToObject(o, "exit_code");
      static const char *const num_keys[] = {"started_at", "ended_at",
                                             "duration_ms", "running_ms",
                                             "output_bytes"};
      for (size_t k = 0; k < sizeof(num_keys) / sizeof(num_keys[0]); k++) {
        double x = 0;
        if (jnum(j, num_keys[k], &x))
          cJSON_AddNumberToObject(o, num_keys[k], x);
        else
          cJSON_AddNullToObject(o, num_keys[k]);
      }
      cJSON_AddItemToArray(arr, o);
    }
  }
  cJSON_Delete(root);
  return arr;
}

static char *build_json(cst_session_t *s, const char *session_id,
                        const char *metrics_path, const char *session_path) {
  traj_t tr;
  memset(&tr, 0, sizeof(tr));
  read_metrics(&tr, metrics_path);
  project_messages(&tr, s, NULL);

  cJSON *root = cJSON_CreateObject();
  if (!root)
    goto fail;
  cJSON_AddNumberToObject(root, "version", 1);
  cJSON_AddStringToObject(root, "session", session_id ? session_id : "");
  cJSON_AddNumberToObject(root, "seq", 0);
  cJSON_AddBoolToObject(root, "busy", 0);
  cJSON_AddNumberToObject(root, "generated_at", os_wall_ms());
  {
    cJSON *jobs = runtime_jobs_json(session_path);
    if (jobs)
      cJSON_AddItemToObject(root, "jobs", jobs);
  }

  cJSON *reqs = cJSON_AddArrayToObject(root, "requests");
  for (int i = 0; reqs && i < tr.nsteps; i++) {
    const step_info_t *si = &tr.steps[i];
    cJSON *o = cJSON_CreateObject();
    if (!o)
      continue;
    cJSON_AddNumberToObject(o, "turn", si->turn);
    cJSON_AddNumberToObject(o, "step", si->step);
    cJSON_AddStringToObject(o, "model", si->model);
    cJSON_AddStringToObject(o, "protocol", si->protocol);
    add_num_or_null(o, "started_at", si->has_started, si->started_at);
    add_num_or_null(o, "ended_at", si->has_ended, si->ended_at);
    add_num_or_null(o, "duration_ms", si->has_duration, si->duration_ms);
    add_num_or_null(o, "ttft_ms", si->has_ttft, si->ttft_ms);
    if (si->has_ok)
      cJSON_AddBoolToObject(o, "ok", si->has_ok > 0);
    else
      cJSON_AddNullToObject(o, "ok");
    if (si->finish_reason[0])
      cJSON_AddStringToObject(o, "finish_reason", si->finish_reason);
    if (si->error[0])
      cJSON_AddStringToObject(o, "error", si->error);
    cJSON *u = usage_json(si);
    if (u)
      cJSON_AddItemToObject(o, "usage", u);
    cJSON_AddItemToArray(reqs, o);
  }

  finish_turns(&tr);
  cJSON *turns = cJSON_AddArrayToObject(root, "turns");
  for (int i = 0; turns && i < tr.nslots; i++)
    cJSON_AddItemToArray(turns, tr.slots[i].obj);

  char *out = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  free(tr.steps);
  free(tr.calls);
  free(tr.turns);
  free(tr.slots);
  free(tr.pending);
  return out;

fail:
  for (int i = 0; i < tr.nslots; i++)
    cJSON_Delete(tr.slots[i].obj);
  free(tr.steps);
  free(tr.calls);
  free(tr.turns);
  free(tr.slots);
  free(tr.pending);
  return NULL;
}

char *cst_trajectory_json(cst_session_t *session, const char *session_id,
                          const char *metrics_path) {
  if (!session)
    return NULL;
  return build_json(session, session_id, metrics_path, cst_session_path(session));
}

char *cst_trajectory_json_path(const char *session_path, const char *session_id,
                               const char *metrics_path) {
  if (!session_path || !session_path[0])
    return NULL;
  FILE *probe = fopen(session_path, "rb");
  if (!probe)
    return NULL;
  fclose(probe);
  cst_session_t *s = cst_session_open(session_path);
  if (!s)
    return NULL;
  char *out = build_json(s, session_id, metrics_path, session_path);
  cst_session_close(s);
  return out;
}

int cst_trajectory_metrics_path(const char *workspace, const char *session_id,
                                char *out, size_t out_sz) {
  if (!out || !out_sz)
    return -1;
  out[0] = 0;
  const char *off = hermit_getenv("METRICS");
  if (off && strcmp(off, "0") == 0)
    return -1;
  const char *override = hermit_getenv("METRICS_PATH");
  if (override && override[0]) {
    snprintf(out, out_sz, "%s", override);
    return 0;
  }
  if (!workspace || !workspace[0])
    workspace = ".";
  char dir[OS_PATH_MAX], agent[OS_PATH_MAX], file[300];
  os_path_join(agent, sizeof(agent), workspace, ".agent");
  os_path_join(dir, sizeof(dir), agent, "metrics");
  snprintf(file, sizeof(file), "%s.jsonl",
           session_id && session_id[0] ? session_id : "session");
  return os_path_join(out, out_sz, dir, file);
}
