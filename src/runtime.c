#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "cst_runtime.h"
#include "cst_tools.h"
#include "cst_sandbox.h"
#include "cst_util.h"
#include "cst_attach.h"
#include "os_compat.h"
#include "cJSON.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define JOBS 64
#define EVENTS 128
#define COMPLETIONS 128
#define HISTORY 256
#define LIVE_CAP 65536
typedef struct {
  struct cst_runtime *runtime;
  pthread_t thread;
  int created, finished, joined, interruptible, exit_code;
  int background, workspace_exclusive, timeout_ms, timed_out;
  int model_silent; /* result already returned synchronously to the caller */
  int stream_artifact; /* disk artifact is full streamed bytes; never overwrite */
  volatile int cancel;
  unsigned long revision;
  double started_ms, finished_ms;
  /* Wall-clock ms (Unix epoch) for display/alignment with transcripts; the
   * monotonic pair above stays for durations and timeouts. Persisted so a
   * trajectory can show a job's start/end after the process restarts. */
  double started_wall_ms, ended_wall_ms;
  /* When a cancel found this job running and non-interruptible: see
   * protect_or_cancel_locked. 0 means "no protected cancel pending". */
  double protected_ms;
  char id[32], kind[24], resource[4096], status[32], cause[64];
  char *output;
  cst_buf_t live;
  size_t output_bytes;
  cst_job_fn run;
  cst_job_free_fn destroy;
  void *data;
} job_t;
struct cst_runtime {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  unsigned long revision, sequence;
  int closing, readonly, delegation, paused, evidence, failures, mutations, last_failure;
  char path[OS_PATH_MAX], status[32], cause[64];
  char *goal, *steering, *summary;
  char *events[EVENTS];
  job_t jobs[JOBS];
  /* Bounded metadata history (no large output): survives hot-slot reuse so
   * trajectories and the jobs UI keep old jobs across turns and restarts. */
  char *history[HISTORY];
  int nhistory;
  cst_job_completion_t completions[COMPLETIONS];
  int ncompletions;
  int completions_dropped; /* model notices evicted from a full ring */
  /* Separate fan-out so TUI can show lines without racing the agent drain. */
  cst_job_completion_t ui_completions[COMPLETIONS];
  int nui_completions;
  cst_runtime_event_fn event_fn;
  void *event_ud;
  pthread_t watchdog;
  int watchdog_started;
  /* Ordered hook dispatch: runtime threads enqueue while holding r->mu; a
   * dedicated thread calls the front-end callback without any runtime lock
   * (so wui_emit's lock can never invert against cst_runtime_json()). */
  pthread_mutex_t hook_mu;
  pthread_cond_t hook_cv;
  pthread_t hook_thread;
  int hook_started;
  struct hook_item *hook_head, *hook_tail;
};
typedef struct hook_item {
  char *type;
  char *json;
  struct hook_item *next;
} hook_item_t;

static void hook_enqueue(cst_runtime_t *r, const char *type, char *json) {
  if (!r || !type || !json) {
    free(json);
    return;
  }
  pthread_mutex_lock(&r->hook_mu);
  if (!r->event_fn || r->closing) {
    pthread_mutex_unlock(&r->hook_mu);
    free(json);
    return;
  }
  hook_item_t *it = calloc(1, sizeof(*it));
  if (it) {
    it->type = strdup(type);
    it->json = json;
    if (r->hook_tail)
      r->hook_tail->next = it;
    else
      r->hook_head = it;
    r->hook_tail = it;
    pthread_cond_signal(&r->hook_cv);
    json = NULL;
  }
  pthread_mutex_unlock(&r->hook_mu);
  free(json);
}
static void *hook_main(void *arg) {
  cst_runtime_t *r = arg;
  pthread_mutex_lock(&r->hook_mu);
  for (;;) {
    while (!r->hook_head && !r->closing)
      pthread_cond_wait(&r->hook_cv, &r->hook_mu);
    if (r->closing && !r->hook_head)
      break;
    if (r->closing) {
      /* Teardown: discard anything not yet delivered. */
      hook_item_t *it = r->hook_head;
      while (it) {
        hook_item_t *nx = it->next;
        free(it->type);
        free(it->json);
        free(it);
        it = nx;
      }
      r->hook_head = r->hook_tail = NULL;
      break;
    }
    hook_item_t *it = r->hook_head;
    r->hook_head = it->next;
    if (!r->hook_head)
      r->hook_tail = NULL;
    cst_runtime_event_fn fn = r->event_fn;
    void *ud = r->event_ud;
    pthread_mutex_unlock(&r->hook_mu);
    if (fn)
      fn(it->type, it->json, ud);
    free(it->type);
    free(it->json);
    free(it);
    pthread_mutex_lock(&r->hook_mu);
  }
  pthread_mutex_unlock(&r->hook_mu);
  return NULL;
}
static void replace(char **dst, const char *s) { free(*dst); *dst = strdup(s ? s : ""); }
static void event_locked(cst_runtime_t *r, const char *type, const char *detail) {
  cJSON *j = cJSON_CreateObject();
  cJSON_AddNumberToObject(j, "sequence", ++r->sequence);
  cJSON_AddNumberToObject(j, "revision", r->revision);
  cJSON_AddStringToObject(j, "type", type);
  cJSON_AddStringToObject(j, "detail", detail ? detail : "");
  cJSON_AddNumberToObject(j, "time_ms", os_now_ms());
  unsigned at = (unsigned)((r->sequence - 1) % EVENTS);
  free(r->events[at]); r->events[at] = cJSON_PrintUnformatted(j);
  cJSON_Delete(j);
  pthread_cond_broadcast(&r->cv);
}
/* Last ~20 lines of output, capped for completion summaries. */
static void job_tail_summary(const char *out, char *dst, size_t dst_sz) {
  dst[0] = 0;
  if (!out || !out[0] || dst_sz < 8)
    return;
  size_t n = strlen(out);
  int lines = 0;
  size_t i = n;
  while (i > 0 && lines < 20) {
    i--;
    if (out[i] == '\n')
      lines++;
  }
  if (i > 0 && out[i] == '\n')
    i++;
  size_t len = n - i;
  if (len > dst_sz - 1)
    len = cst_utf8_floor(out + i, dst_sz - 1);
  /* Flatten newlines to " | " for one-line reports. */
  size_t o = 0;
  for (size_t k = 0; k < len && o + 4 < dst_sz; k++) {
    char c = out[i + k];
    if (c == '\n' || c == '\r') {
      if (o > 0 && dst[o - 1] != ' ') {
        dst[o++] = ' ';
        dst[o++] = '|';
        dst[o++] = ' ';
      }
      continue;
    }
    dst[o++] = c;
  }
  dst[o] = 0;
}

static void fill_completion(cst_job_completion_t *c, job_t *j) {
  memset(c, 0, sizeof(*c));
  snprintf(c->id, sizeof(c->id), "%s", j->id);
  snprintf(c->kind, sizeof(c->kind), "%s", j->kind);
  snprintf(c->status, sizeof(c->status), "%s", j->status);
  c->exit_code = j->exit_code;
  c->ms = 0;
  if (j->started_ms > 0 && j->finished_ms >= j->started_ms)
    c->ms = (long)(j->finished_ms - j->started_ms + 0.5);
  const char *out = j->output ? j->output : (j->live.buf ? j->live.buf : "");
  char tail[160];
  job_tail_summary(out, tail, sizeof(tail));
  if (tail[0])
    snprintf(c->summary, sizeof(c->summary), "exit=%d %s", j->exit_code, tail);
  else
    snprintf(c->summary, sizeof(c->summary), "exit=%d", j->exit_code);
}

static void ring_push(cst_job_completion_t *ring, int *n, job_t *j,
                      int *dropped) {
  if (*n >= COMPLETIONS) {
    memmove(ring, ring + 1, (COMPLETIONS - 1) * sizeof(ring[0]));
    *n = COMPLETIONS - 1;
    if (dropped)
      (*dropped)++;
  }
  fill_completion(&ring[(*n)++], j);
}

static void push_completion_locked(cst_runtime_t *r, job_t *j) {
  if (!j->model_silent)
    ring_push(r->completions, &r->ncompletions, j, &r->completions_dropped);
  ring_push(r->ui_completions, &r->nui_completions, j, NULL);
}

static cJSON *job_json(job_t *j) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "job_id", j->id);
  cJSON_AddStringToObject(o, "kind", j->kind);
  cJSON_AddStringToObject(o, "status", j->status);
  cJSON_AddStringToObject(o, "cancel_source", j->cause);
  cJSON_AddStringToObject(o, "resource", j->resource);
  cJSON_AddBoolToObject(o, "interruptible", j->interruptible);
  cJSON_AddBoolToObject(o, "background", j->background != 0);
  if (j->workspace_exclusive)
    cJSON_AddBoolToObject(o, "workspace_exclusive", 1);
  if (j->timed_out)
    cJSON_AddBoolToObject(o, "timed_out", 1);
  if (j->timeout_ms > 0)
    cJSON_AddNumberToObject(o, "timeout_ms", j->timeout_ms);
  cJSON_AddNumberToObject(o, "revision", j->revision);
  cJSON_AddNumberToObject(o, "exit_code", j->exit_code);
  if (j->started_wall_ms > 0)
    cJSON_AddNumberToObject(o, "started_at", j->started_wall_ms);
  else
    cJSON_AddNullToObject(o, "started_at");
  if (j->started_wall_ms > 0 && j->ended_wall_ms >= j->started_wall_ms)
    cJSON_AddNumberToObject(o, "ended_at", j->ended_wall_ms);
  else
    cJSON_AddNullToObject(o, "ended_at");
  if (j->started_wall_ms > 0 && j->finished &&
      j->ended_wall_ms >= j->started_wall_ms)
    cJSON_AddNumberToObject(o, "duration_ms",
                            j->ended_wall_ms - j->started_wall_ms);
  else if (j->started_ms > 0 && j->finished_ms >= j->started_ms)
    cJSON_AddNumberToObject(o, "duration_ms",
                            (double)(j->finished_ms - j->started_ms));
  /* A job that is still running has no duration yet, and that is exactly the
   * number someone staring at a stuck job needs. */
  else if (!j->finished && j->started_wall_ms > 0)
    cJSON_AddNumberToObject(o, "running_ms",
                            os_wall_ms() - j->started_wall_ms > 0
                                ? os_wall_ms() - j->started_wall_ms
                                : 0);
  else if (!j->finished && j->started_ms > 0)
    cJSON_AddNumberToObject(o, "running_ms", os_now_ms() - j->started_ms);
  const char *out = (j->output && j->output[0])
                        ? j->output
                        : (j->live.buf ? j->live.buf : (j->output ? j->output : ""));
  size_t full = strlen(out);
  size_t total = j->output_bytes > full ? j->output_bytes : full;
  size_t len = full;
  if (len > 8192) len = cst_utf8_floor(out, 8192);
  cJSON_AddItemToObject(o, "output", cJSON_CreateStringReference(""));
  char *snippet = malloc(len + 1);
  if (snippet) { memcpy(snippet, out, len); snippet[len] = 0; cJSON_ReplaceItemInObject(o, "output", cJSON_CreateString(snippet)); free(snippet); }
  cJSON_AddBoolToObject(o, "truncated", total > len);
  cJSON_AddNumberToObject(o, "output_bytes", (double)total);
  cJSON_AddStringToObject(o, "artifact", j->id);
  if (total > len)
    cJSON_AddNumberToObject(o, "next_offset", (double)len);
  char summary[200];
  job_tail_summary(out, summary, sizeof(summary));
  if (summary[0])
    cJSON_AddStringToObject(o, "summary", summary);
  return o;
}

static char *job_json_string(job_t *j) {
  cJSON *o = job_json(j);
  char *s = o ? cJSON_PrintUnformatted(o) : NULL;
  cJSON_Delete(o);
  return s;
}

/* History holds metadata only: the full bytes stay in the per-job artifact
 * (`<session>.task-v2.json.<job-id>`) and are read on demand. */
static void history_add_locked(cst_runtime_t *r, job_t *j) {
  cJSON *o = job_json(j);
  if (!o)
    return;
  cJSON_ReplaceItemInObject(o, "output", cJSON_CreateString(""));
  char *s = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  if (!s)
    return;
  if (r->nhistory >= HISTORY) {
    free(r->history[0]);
    memmove(r->history, r->history + 1, (HISTORY - 1) * sizeof(r->history[0]));
    r->nhistory = HISTORY - 1;
  }
  r->history[r->nhistory++] = s;
}

static cJSON *state_locked(cst_runtime_t *r) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddNumberToObject(o, "version", 2);
  cJSON_AddNumberToObject(o, "revision", r->revision);
  cJSON_AddNumberToObject(o, "sequence", r->sequence);
  cJSON_AddStringToObject(o, "goal", r->goal ? r->goal : "");
  cJSON_AddStringToObject(o, "status", r->status);
  cJSON_AddStringToObject(o, "cancel_source", r->cause);
  cJSON_AddStringToObject(o, "summary", r->summary ? r->summary : "");
  cJSON_AddBoolToObject(o, "read_only", r->readonly);
  cJSON_AddBoolToObject(o, "delegation", r->delegation);
  cJSON_AddBoolToObject(o, "paused", r->paused);
  cJSON_AddNumberToObject(o, "evidence_count", r->evidence);
  cJSON_AddNumberToObject(o, "failed_tools", r->failures);
  cJSON_AddNumberToObject(o, "mutations", r->mutations);
  cJSON_AddNumberToObject(o, "saved_at", os_wall_ms());
  cJSON *jobs = cJSON_AddArrayToObject(o, "jobs");
  for (int i = 0; i < JOBS; i++) if (r->jobs[i].created)
    cJSON_AddItemToArray(jobs, job_json(&r->jobs[i]));
  cJSON *history = cJSON_AddArrayToObject(o, "history");
  for (int i = 0; i < r->nhistory; i++) {
    cJSON *h = r->history[i] ? cJSON_Parse(r->history[i]) : NULL;
    if (h)
      cJSON_AddItemToArray(history, h);
  }
  cJSON *comps = cJSON_AddArrayToObject(o, "completions");
  for (int i = 0; i < r->ncompletions; i++) {
    cst_job_completion_t *c = &r->completions[i];
    cJSON *row = cJSON_CreateObject();
    cJSON_AddStringToObject(row, "job_id", c->id);
    cJSON_AddStringToObject(row, "kind", c->kind);
    cJSON_AddStringToObject(row, "status", c->status);
    cJSON_AddStringToObject(row, "summary", c->summary);
    cJSON_AddNumberToObject(row, "exit_code", c->exit_code);
    cJSON_AddNumberToObject(row, "duration_ms", (double)c->ms);
    cJSON_AddItemToArray(comps, row);
  }
  cJSON *events = cJSON_AddArrayToObject(o, "events");
  unsigned long first = r->sequence > EVENTS ? r->sequence - EVENTS : 0;
  for (unsigned long i = first; i < r->sequence; i++) {
    cJSON *e = r->events[i % EVENTS] ? cJSON_Parse(r->events[i % EVENTS]) : NULL;
    if (e) cJSON_AddItemToArray(events, e);
  }
  return o;
}
static void save_locked(cst_runtime_t *r) {
  cJSON *o = state_locked(r);
  char *text = cJSON_PrintUnformatted(o); cJSON_Delete(o);
  char tmp[OS_PATH_MAX + 8];
  snprintf(tmp, sizeof(tmp), "%s.tmp", r->path);
  FILE *f = text ? fopen(tmp, "wb") : NULL;
  if (f) { int ok = fputs(text, f) >= 0; if (fclose(f)) ok = 0; if (ok) os_rename_replace(tmp, r->path); }
  free(text);
}
static void *watchdog_main(void *arg) {
  cst_runtime_t *r = arg;
  pthread_mutex_lock(&r->mu);
  while (!r->closing) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 100 * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
      ts.tv_sec++;
      ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&r->cv, &r->mu, &ts);
    if (r->closing)
      break;
    double now = os_now_ms();
    for (int i = 0; i < JOBS; i++) {
      job_t *j = &r->jobs[i];
      if (!j->created || j->finished || j->timeout_ms <= 0 ||
          j->started_ms <= 0 || j->timed_out)
        continue;
      if (now - j->started_ms < j->timeout_ms)
        continue;
      j->timed_out = 1;
      j->cancel = 1;
      if (!j->cause[0])
        snprintf(j->cause, sizeof(j->cause), "timeout");
      event_locked(r, "job_timeout", j->id);
    }
    pthread_cond_broadcast(&r->cv);
  }
  pthread_mutex_unlock(&r->mu);
  return NULL;
}
cst_runtime_t *cst_runtime_open(const char *session) {
  cst_runtime_t *r = calloc(1, sizeof(*r));
  if (!r) return NULL;
  pthread_mutex_init(&r->mu, NULL); pthread_cond_init(&r->cv, NULL);
  pthread_mutex_init(&r->hook_mu, NULL); pthread_cond_init(&r->hook_cv, NULL);
  r->delegation = 1; snprintf(r->status, sizeof(r->status), "idle");
  if (snprintf(r->path, sizeof(r->path), "%s.task-v2.json", session) >= (int)sizeof(r->path)) {
    cst_runtime_close(r); return NULL;
  }
  /* Restore history for display, never restart interrupted external actions. */
  FILE *f = fopen(r->path, "rb");
  if (f) {
    cst_buf_t b = {0}; char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) && b.len < 1024 * 1024) cst_buf_append(&b, buf, n);
    fclose(f); cJSON *o = cJSON_Parse(b.buf ? b.buf : ""); cst_buf_free(&b);
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "revision");
    if (cJSON_IsNumber(v)) r->revision = (unsigned long)v->valuedouble;
    v = cJSON_GetObjectItemCaseSensitive(o, "sequence");
    if (cJSON_IsNumber(v)) r->sequence = (unsigned long)v->valuedouble;
    r->readonly = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "read_only"));
    v = cJSON_GetObjectItemCaseSensitive(o, "delegation");
    if (cJSON_IsBool(v)) r->delegation = cJSON_IsTrue(v);
    r->paused = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "paused"));
    v = cJSON_GetObjectItemCaseSensitive(o, "goal");
    if (cJSON_IsString(v)) replace(&r->goal, v->valuestring);
    v = cJSON_GetObjectItemCaseSensitive(o, "summary");
    if (cJSON_IsString(v)) replace(&r->summary, v->valuestring);
    v = cJSON_GetObjectItemCaseSensitive(o, "status");
    if (cJSON_IsString(v)) snprintf(r->status, sizeof(r->status), "%s", !strcmp(v->valuestring, "running") ? "interrupted" : v->valuestring);
    v = cJSON_GetObjectItemCaseSensitive(o, "cancel_source");
    if (cJSON_IsString(v)) snprintf(r->cause, sizeof(r->cause), "%s", v->valuestring);
    const cJSON *event;
    cJSON_ArrayForEach(event, cJSON_GetObjectItemCaseSensitive(o, "events")) {
      v = cJSON_GetObjectItemCaseSensitive(event, "sequence");
      if (cJSON_IsNumber(v) && v->valuedouble > 0) {
        unsigned at = ((unsigned long)v->valuedouble - 1) % EVENTS;
        free(r->events[at]); r->events[at] = cJSON_PrintUnformatted(event);
      }
    }
    double saved_at = 0;
    v = cJSON_GetObjectItemCaseSensitive(o, "saved_at");
    if (cJSON_IsNumber(v)) saved_at = v->valuedouble;
    const cJSON *h;
    cJSON_ArrayForEach(h, cJSON_GetObjectItemCaseSensitive(o, "history")) {
      char *hs = cJSON_PrintUnformatted(h);
      if (!hs) continue;
      if (r->nhistory >= HISTORY) {
        free(r->history[0]);
        memmove(r->history, r->history + 1, (HISTORY - 1) * sizeof(r->history[0]));
        r->nhistory = HISTORY - 1;
      }
      r->history[r->nhistory++] = hs;
    }
    const cJSON *j;
    cJSON_ArrayForEach(j, cJSON_GetObjectItemCaseSensitive(o, "jobs")) {
      for (int i = 0; i < JOBS; i++) if (!r->jobs[i].created) {
        job_t *job = &r->jobs[i]; job->created = job->finished = job->joined = 1;
        v = cJSON_GetObjectItemCaseSensitive(j, "revision");
        if (cJSON_IsNumber(v)) job->revision = (unsigned long)v->valuedouble;
        v = cJSON_GetObjectItemCaseSensitive(j, "exit_code");
        if (cJSON_IsNumber(v)) job->exit_code = v->valueint;
        v = cJSON_GetObjectItemCaseSensitive(j, "started_at");
        if (cJSON_IsNumber(v)) job->started_wall_ms = v->valuedouble;
        v = cJSON_GetObjectItemCaseSensitive(j, "ended_at");
        if (cJSON_IsNumber(v)) job->ended_wall_ms = v->valuedouble;
        v = cJSON_GetObjectItemCaseSensitive(j, "duration_ms");
        if (cJSON_IsNumber(v) && job->started_wall_ms > 0 &&
            job->ended_wall_ms <= 0)
          job->ended_wall_ms = job->started_wall_ms + v->valuedouble;
        const char *keys[] = {"job_id", "kind", "resource", "output"};
        char *fields[] = {job->id, job->kind, job->resource};
        size_t sizes[] = {sizeof(job->id), sizeof(job->kind), sizeof(job->resource)};
        for (int k = 0; k < 3; k++) { v = cJSON_GetObjectItemCaseSensitive(j, keys[k]); if (cJSON_IsString(v)) snprintf(fields[k], sizes[k], "%s", v->valuestring); }
        v = cJSON_GetObjectItemCaseSensitive(j, "output");
        replace(&job->output, cJSON_IsString(v) ? v->valuestring : "");
        job->background = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "background"));
        job->workspace_exclusive = !strcmp(job->resource, "workspace");
        job->timed_out = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "timed_out"));
        v = cJSON_GetObjectItemCaseSensitive(j, "timeout_ms");
        if (cJSON_IsNumber(v)) job->timeout_ms = v->valueint;
        v = cJSON_GetObjectItemCaseSensitive(j, "output_bytes");
        if (cJSON_IsNumber(v) && v->valuedouble > 0)
          job->output_bytes = (size_t)v->valuedouble;
        unsigned long saved_rev, saved_seq; int end = 0;
        if (sscanf(job->id, "job-%lu-%lu%n", &saved_rev, &saved_seq, &end) == 2 && !job->id[end]) {
          char artifact[OS_PATH_MAX + 64]; snprintf(artifact, sizeof(artifact), "%s.%s", r->path, job->id);
          FILE *full = fopen(artifact, "rb");
          if (full) {
            cst_buf_t output = {0}; char chunk[4096]; size_t bytes;
            while (output.len < 512 * 1024 && (bytes = fread(chunk, 1, sizeof(chunk), full))) cst_buf_append(&output, chunk, bytes);
            fclose(full); free(job->output); job->output = cst_buf_steal(&output);
            if (job->output && strlen(job->output) > job->output_bytes)
              job->output_bytes = strlen(job->output);
          }
        }
        v = cJSON_GetObjectItemCaseSensitive(j, "status");
        snprintf(job->status, sizeof(job->status), "%s", cJSON_IsString(v) ? v->valuestring : "interrupted");
        if (!strcmp(job->status, "running") || !strcmp(job->status, "queued") || !strcmp(job->status, "running_protected"))
          snprintf(job->status, sizeof(job->status), "interrupted");
        /* An interrupted job gets a plausible end time from the last save so
         * the timeline does not show an endless running span after restart. */
        if (job->started_wall_ms > 0 && job->ended_wall_ms < job->started_wall_ms)
          job->ended_wall_ms = saved_at >= job->started_wall_ms
                                   ? saved_at
                                   : job->started_wall_ms;
        break;
      }
    }
    cJSON_Delete(o);
  }
  if (os_thread_create(&r->watchdog, watchdog_main, r) == 0)
    r->watchdog_started = 1;
  if (os_thread_create(&r->hook_thread, hook_main, r) == 0)
    r->hook_started = 1;
  return r;
}
unsigned long cst_runtime_revision(cst_runtime_t *r) {
  if (!r) return 0;
  pthread_mutex_lock(&r->mu); unsigned long v = r->revision; pthread_mutex_unlock(&r->mu); return v;
}
void cst_runtime_set_event_hook(cst_runtime_t *r, cst_runtime_event_fn fn,
                                void *ud) {
  if (!r)
    return;
  pthread_mutex_lock(&r->hook_mu);
  r->event_fn = fn;
  r->event_ud = ud;
  pthread_mutex_unlock(&r->hook_mu);
}
unsigned long cst_runtime_begin(cst_runtime_t *r, const char *goal) {
  if (!r) return 0;
  pthread_mutex_lock(&r->mu);
  r->revision++; r->evidence = r->failures = r->mutations = r->last_failure = 0;
  /* A new user turn clears pause: pause is a control for the previous turn,
   * not a sticky lock across messages (resume is still available mid-turn). */
  r->paused = 0;
  replace(&r->goal, goal); replace(&r->summary, ""); r->cause[0] = 0;
  snprintf(r->status, sizeof(r->status), "running");
  event_locked(r, "task_started", ""); save_locked(r);
  unsigned long v = r->revision; pthread_mutex_unlock(&r->mu); return v;
}
/* Refuse to interrupt a running job whose side effects we cannot undo. The
 * job keeps running (and keeps its resource) until it finishes on its own.
 *
 * The danger this protects against is a *stuck* job: nothing else can use
 * the workspace while a protected job holds it, so if the job never returns
 * the whole session is wedged -- every later write is refused with "a job
 * owns this workspace". A second cancel therefore escalates (see
 * cancel_locked / cst_job_cancel), so a hung job can always be released. */
static void protect_locked(job_t *j) {
  snprintf(j->status, sizeof(j->status), "running_protected");
  j->protected_ms = os_now_ms();
}
static void cancel_locked(cst_runtime_t *r, const char *source, int force) {
  snprintf(r->cause, sizeof(r->cause), "%s", source);
  for (int i = 0; i < JOBS; i++) {
    job_t *j = &r->jobs[i]; if (!j->created || j->finished) continue;
    snprintf(j->cause, sizeof(j->cause), "%s", source);
    /* A job that has not started yet has no side effect to protect: it must
     * always take the flag. Otherwise it stays parked in job_main's wait loop
     * -- it is marked "queued", so conflict_locked() counts it as an occupant,
     * and since it never runs it never finishes, so every later command queues
     * behind it forever. (A job that is already running keeps its protection:
     * letting "rm -rf" finish beats killing it halfway.) A hung protected job
     * is released by an explicit second cst_job_cancel, not by this
     * broadcast path -- steering must not kill a job it merely re-scoped. */
    if (j->interruptible || force || !strcmp(j->status, "queued")) j->cancel = 1;
    else protect_locked(j);
  }
  event_locked(r, "cancel_requested", source);
  /* Wake queued jobs so they observe cancel/status changes immediately. */
  pthread_cond_broadcast(&r->cv);
}
void cst_runtime_cancel(cst_runtime_t *r, const char *source, int force) {
  if (!r) return;
  pthread_mutex_lock(&r->mu); cancel_locked(r, source, force);
  snprintf(r->status, sizeof(r->status), "cancelled"); save_locked(r); pthread_mutex_unlock(&r->mu);
}
int cst_runtime_steer(cst_runtime_t *r, const char *message, int ro, int delegate) {
  if (!r || !message || !message[0]) return -1;
  pthread_mutex_lock(&r->mu);
  r->revision++; if (ro >= 0) r->readonly = !!ro; if (delegate >= 0) r->delegation = !!delegate;
  snprintf(r->status, sizeof(r->status), "running");
  if (r->steering) { cst_buf_t b = {0}; cst_buf_printf(&b, "%s\n%s", r->steering, message); free(r->steering); r->steering = cst_buf_steal(&b); }
  else replace(&r->steering, message);
  cancel_locked(r, "instruction_changed", 0); event_locked(r, "steering", message); save_locked(r);
  pthread_mutex_unlock(&r->mu); return 0;
}
char *cst_runtime_take_steering(cst_runtime_t *r) {
  if (!r) return NULL;
  pthread_mutex_lock(&r->mu); char *s = r->steering; r->steering = NULL; pthread_mutex_unlock(&r->mu); return s;
}
void cst_runtime_flags(cst_runtime_t *r, int *ro, int *delegate, int *paused) {
  if (ro) *ro = 0;
  if (delegate) *delegate = 1;
  if (paused) *paused = 0;
  if (!r) return;
  pthread_mutex_lock(&r->mu);
  if (ro) *ro = r->readonly;
  if (delegate) *delegate = r->delegation;
  if (paused) *paused = r->paused;
  pthread_mutex_unlock(&r->mu);
}
int cst_runtime_controls(cst_runtime_t *r, int ro, int delegate, int paused) {
  if (!r) return -1;
  pthread_mutex_lock(&r->mu); r->revision++;
  if (ro >= 0) r->readonly = !!ro;
  if (delegate >= 0) r->delegation = !!delegate;
  if (paused >= 0) r->paused = !!paused;
  /* Changing controls (e.g. toggling pause) must not kill running jobs or
   * pollute the status of already-finished ones; pause only holds queued jobs. */
  event_locked(r, "controls", "updated"); save_locked(r);
  pthread_cond_broadcast(&r->cv); pthread_mutex_unlock(&r->mu); return 0;
}
int cst_runtime_check(cst_runtime_t *r, unsigned long v, int mutating, int delegate) {
  if (!r) return 1;
  pthread_mutex_lock(&r->mu);
  int ok = !r->closing && !r->paused && (!v || v == r->revision) && !(mutating && r->readonly) && !(delegate && !r->delegation);
  pthread_mutex_unlock(&r->mu); return ok;
}
char *cst_runtime_evidence(cst_runtime_t *r, const char *tool, int code,
                           const char *out, size_t output_len, int mutating) {
  if (!r) return NULL;
  pthread_mutex_lock(&r->mu);
  int next_ev = r->evidence + 1;
  char ref[96], path[OS_PATH_MAX + 128];
  snprintf(ref, sizeof(ref), "evidence-%lu-%d", r->revision, next_ev);
  snprintf(path, sizeof(path), "%s.%s", r->path, ref);
  FILE *f = fopen(path, "wb");
  int ok = 0;
  if (f) {
    size_t want = out ? output_len : 0;
    ok = (!want || fwrite(out, 1, want, f) == want) && !ferror(f);
    if (fclose(f) != 0) ok = 0;
  }
  if (!ok) {
    remove(path);
    pthread_mutex_unlock(&r->mu);
    return NULL;
  }
  r->evidence = next_ev;
  if (code != 130) {
    if (code) r->failures++; else if (mutating) r->mutations++;
    if (mutating) r->last_failure = (code != 0);
  }
  char detail[256]; snprintf(detail, sizeof(detail), "%s exit=%d", tool, code);
  event_locked(r, "evidence", detail);
  char *ret = strdup(ref);
  pthread_mutex_unlock(&r->mu);
  return ret;
}
int cst_runtime_jobs_pending(cst_runtime_t *r) {
  if (!r) return 0;
  int n = 0; pthread_mutex_lock(&r->mu);
  for (int i = 0; i < JOBS; i++) n += r->jobs[i].created && !r->jobs[i].finished;
  pthread_mutex_unlock(&r->mu); return n;
}
int cst_runtime_blocking_jobs_pending(cst_runtime_t *r) {
  if (!r) return 0;
  int n = 0; pthread_mutex_lock(&r->mu);
  for (int i = 0; i < JOBS; i++)
    n += r->jobs[i].created && !r->jobs[i].finished && !r->jobs[i].background;
  pthread_mutex_unlock(&r->mu); return n;
}
/* Jobs blocking `resource`, with the names the caller needs to act on them:
 * "job-3-7(shell,running,45s)" -- a bare "busy" left the model with no way to
 * find the owner, so a stuck job blocked every later write with an error
 * nobody could resolve. dst may be NULL (count only).
 *
 * A queued job is not an owner: it holds nothing yet, job_main() has not even
 * started, and it is waiting for the resource too. Counting it deadlocked the
 * whole tool layer -- the queued job could not run while another job held the
 * resource, and the gate refused every new call because of the queued one. */
static int owners_locked(cst_runtime_t *r, const char *resource, char *dst,
                         size_t dst_sz) {
  int n = 0;
  if (dst && dst_sz) dst[0] = 0;
  if (!resource) return 0;
  for (int i = 0; i < JOBS; i++) {
    job_t *j = &r->jobs[i];
    if (!j->created || j->finished || !j->resource[0]) continue;
    if (!strcmp(j->status, "queued")) continue;
    if (strcmp(j->resource, "*") && strcmp(j->resource, resource)) continue;
    n++;
    if (!dst || !dst_sz || n > 4) continue;
    size_t used = strlen(dst);
    if (used + 80 > dst_sz) continue;
    char age[32] = "";
    if (j->started_ms > 0)
      snprintf(age, sizeof(age), ",%lds",
               (long)((os_now_ms() - j->started_ms) / 1000));
    snprintf(dst + used, dst_sz - used, "%s%s(%s,%s%s)", used ? ", " : "",
             j->id, j->kind, j->status, age);
  }
  return n;
}
int cst_runtime_resource_busy(cst_runtime_t *r, const char *resource) {
  if (!r) return 0;
  pthread_mutex_lock(&r->mu); int busy = owners_locked(r, resource, NULL, 0) > 0;
  pthread_mutex_unlock(&r->mu); return busy;
}
int cst_runtime_resource_owners(cst_runtime_t *r, const char *resource,
                                char *dst, size_t dst_sz) {
  if (dst && dst_sz) dst[0] = 0;
  if (!r) return 0;
  pthread_mutex_lock(&r->mu);
  int n = owners_locked(r, resource, dst, dst_sz);
  pthread_mutex_unlock(&r->mu); return n;
}
/* Only explicit `resource=workspace` jobs gate file tools; default shell jobs
 * no longer hold the workspace, so background work never freezes it. */
int cst_runtime_workspace_exclusive_owners(cst_runtime_t *r, char *dst,
                                           size_t dst_sz) {
  int n = 0;
  if (dst && dst_sz) dst[0] = 0;
  if (!r) return 0;
  pthread_mutex_lock(&r->mu);
  for (int i = 0; i < JOBS; i++) {
    job_t *j = &r->jobs[i];
    if (!j->created || j->finished || !j->workspace_exclusive) continue;
    if (!strcmp(j->status, "queued")) continue;
    n++;
    if (!dst || !dst_sz || n > 4) continue;
    size_t used = strlen(dst);
    if (used + 80 > dst_sz) continue;
    char age[32] = "";
    if (j->started_ms > 0)
      snprintf(age, sizeof(age), ",%lds",
               (long)((os_now_ms() - j->started_ms) / 1000));
    snprintf(dst + used, dst_sz - used, "%s%s(%s,%s%s)", used ? ", " : "",
             j->id, j->kind, j->status, age);
  }
  pthread_mutex_unlock(&r->mu);
  return n;
}
int cst_runtime_current_jobs_pending(cst_runtime_t *r) {
  if (!r) return 0;
  int n = 0; pthread_mutex_lock(&r->mu);
  for (int i = 0; i < JOBS; i++) {
    job_t *j = &r->jobs[i];
    if (j->created && !j->finished && !j->background && j->revision == r->revision)
      n++;
  }
  pthread_mutex_unlock(&r->mu); return n;
}
int cst_runtime_finish(cst_runtime_t *r, const char *status, const char *summary, int action, char *err, size_t n) {
  if (!r) return 0;
  if (strcmp(status, "completed") && strcmp(status, "partial") && strcmp(status, "blocked") && strcmp(status, "cancelled")) { snprintf(err, n, "invalid task status"); return -1; }
  pthread_mutex_lock(&r->mu);
  if (!strcmp(status, "completed") && (!strcmp(r->status, "partial") || !strcmp(r->status, "blocked") || !strcmp(r->status, "cancelled"))) {
    pthread_mutex_unlock(&r->mu); return 0;
  }
  int pending = 0;
  for (int i = 0; i < JOBS; i++)
    pending += r->jobs[i].created && !r->jobs[i].finished && !r->jobs[i].background;
  int ok = strcmp(status, "completed") || (!pending && !r->last_failure && (!action || r->evidence > 0));
  if (!ok) snprintf(err, n, pending ? "jobs are still running; wait for their results" : r->last_failure ? "last action failed; verify recovery or report partial/blocked" : "action requires tool evidence");
  else { snprintf(r->status, sizeof(r->status), "%s", status); replace(&r->summary, summary); event_locked(r, "task_finished", status); save_locked(r); }
  pthread_mutex_unlock(&r->mu); return ok ? 0 : -1;
}
char *cst_runtime_json(cst_runtime_t *r) {
  if (!r) return strdup("{}");
  pthread_mutex_lock(&r->mu); cJSON *o = state_locked(r); char *s = cJSON_PrintUnformatted(o); cJSON_Delete(o); pthread_mutex_unlock(&r->mu); return s;
}
static int conflict_locked(job_t *j) {
  if (!j->resource[0]) return 0;
  for (int i = 0; i < JOBS; i++) {
    job_t *other = &j->runtime->jobs[i];
    if (other == j || !other->created || other->finished || !other->resource[0]) continue;
    if (strcmp(other->status, "running") && strcmp(other->status, "running_protected")) continue;
    if (!strcmp(other->resource, "*") || !strcmp(j->resource, "*") || !strcmp(other->resource, j->resource)) return 1;
  }
  return 0;
}
static void live_append(job_t *j, const char *data, size_t n) {
  cst_buf_append(&j->live, data, n);
  if (j->live.len > LIVE_CAP) {
    size_t drop = j->live.len - LIVE_CAP;
    /* Drop to a UTF-8 codepoint boundary so the tail never starts mid-glyph. */
    while (drop < j->live.len && ((unsigned char)j->live.buf[drop] & 0xC0) == 0x80)
      drop++;
    memmove(j->live.buf, j->live.buf + drop, j->live.len - drop);
    j->live.len -= drop;
    if (j->live.buf)
      j->live.buf[j->live.len] = 0;
  }
}
static void job_output(const char *data, size_t n, void *p) {
  job_t *j = p; cst_runtime_t *r = j->runtime;
  if (!data || !n)
    return;
  pthread_mutex_lock(&r->mu);
  unsigned long off = (unsigned long)j->output_bytes;
  j->output_bytes += n;
  live_append(j, data, n);
  /* Stream output to the artifact as it arrives, so running jobs are readable
   * beyond the small in-memory tail and keep it after completion. */
  char artifact[OS_PATH_MAX + 64];
  snprintf(artifact, sizeof(artifact), "%s.%s", r->path, j->id);
  FILE *f = fopen(artifact, "ab");
  if (f) {
    fwrite(data, 1, n, f);
    fclose(f);
  }
  size_t sent = n;
  const char *sdata = data;
  if (sent > LIVE_CAP) {
    sdata += sent - LIVE_CAP;
    sent = LIVE_CAP;
  }
  cJSON *ev = cJSON_CreateObject();
  if (ev) {
    cJSON_AddStringToObject(ev, "job_id", j->id);
    char *b64 = cst_base64_encode(sdata, sent);
    if (b64) {
      cJSON_AddStringToObject(ev, "data", b64);
      free(b64);
    }
    cJSON_AddNumberToObject(ev, "offset", (double)(off + (n - sent)));
    cJSON_AddNumberToObject(ev, "bytes", (double)sent);
    cJSON_AddBoolToObject(ev, "background", j->background != 0);
    char *js = cJSON_PrintUnformatted(ev);
    cJSON_Delete(ev);
    hook_enqueue(r, "job_output", js);
  }
  event_locked(r, "job_output", j->id);
  pthread_mutex_unlock(&r->mu);
}
static void *job_main(void *p) {
  job_t *j = p; cst_runtime_t *r = j->runtime;
  pthread_mutex_lock(&r->mu);
  while (!j->cancel && !r->closing && (r->paused || conflict_locked(j))) pthread_cond_wait(&r->cv, &r->mu);
  int cancelled = j->cancel || r->closing;
  snprintf(j->status, sizeof(j->status), "%s", cancelled ? "cancelled" : "running");
  j->started_ms = os_now_ms();
  j->started_wall_ms = os_wall_ms();
  event_locked(r, "job_started", j->id);
  save_locked(r); /* persist start time for trajectory/job_read after reload */
  hook_enqueue(r, "job_started", job_json_string(j));
  pthread_mutex_unlock(&r->mu);
  cst_tool_result_t result = {0};
  int rc = -1;
  os_output_observer_t observer = {job_output, j};
  if (!cancelled) { os_set_cancel_flag(&j->cancel); os_set_output_observer(&observer); rc = j->run(j->data, &j->cancel, &result); os_set_output_observer(NULL); os_set_cancel_flag(NULL); }
  if (j->destroy) j->destroy(j->data);
  pthread_mutex_lock(&r->mu);
  /* Cancellation before/during the run yields 130. A cancel that arrives
   * after the run returns must not rewrite a real exit: success stays
   * completed, and a failed command stays failed (cause still records the
   * cancel source). */
  if (cancelled)
    j->exit_code = 130;
  else if (rc)
    j->exit_code = j->cancel ? 130 : 1;
  else
    j->exit_code = result.exit_code;
  if (j->timed_out) {
    j->exit_code = 124;
    if (!j->cause[0])
      snprintf(j->cause, sizeof(j->cause), "timeout");
  }
  if (j->revision == r->revision && j->exit_code != 130 &&
      (!j->cancel || j->timed_out))
    r->last_failure = j->exit_code != 0;
  size_t out_len = result.out ? (result.out_len ? result.out_len : strlen(result.out)) : 0;
  j->output = result.out ? result.out : strdup(""); result.out = NULL;
  char artifact[OS_PATH_MAX + 64]; snprintf(artifact, sizeof(artifact), "%s.%s", r->path, j->id);
  if (j->stream_artifact) {
    /* Runtime shell already appended every streamed byte to disk. Never
     * truncate that full artifact with the capped result buffer; only write
     * a fallback when nothing reached the disk file. */
    size_t fsz = 0;
    FILE *rf = fopen(artifact, "rb");
    if (rf) { if (fseek(rf, 0, SEEK_END) == 0) { long s = ftell(rf); if (s > 0) fsz = (size_t)s; } fclose(rf); }
    if (fsz == 0 && out_len > 0) {
      FILE *file = fopen(artifact, "wb");
      if (file) {
        size_t w = fwrite(j->output, 1, out_len, file);
        int ok = (w == out_len && !ferror(file));
        if (fclose(file) != 0) ok = 0;
        if (ok) j->output_bytes = out_len;
      }
    }
  } else {
    /* Keep streamed bytes when the job returned no captured buffer. */
    if (out_len > j->output_bytes)
      j->output_bytes = out_len;
    if (out_len > 0) {
      FILE *file = fopen(artifact, "wb");
      if (file) {
        size_t w = fwrite(j->output, 1, out_len, file);
        int ok = (w == out_len && !ferror(file));
        if (fclose(file) != 0) ok = 0;
        if (ok) j->output_bytes = out_len;
      }
    }
  }
  j->finished = 1;
  j->finished_ms = os_now_ms();
  j->ended_wall_ms = os_wall_ms();
  if (j->ended_wall_ms < j->started_wall_ms)
    j->ended_wall_ms = j->started_wall_ms;
  if (j->exit_code == 124 && !j->cause[0]) snprintf(j->cause, sizeof(j->cause), "timeout");
  snprintf(j->status, sizeof(j->status), "%s", j->exit_code == 130 ? "cancelled" : j->exit_code ? "failed" : "completed");
  history_add_locked(r, j);
  snprintf(artifact, sizeof(artifact), "%s.%s.json", r->path, j->id);
  cJSON *archived = job_json(j); char *archive = cJSON_PrintUnformatted(archived); cJSON_Delete(archived);
  FILE *file = archive ? fopen(artifact, "wb") : NULL; if (file) { fputs(archive, file); fclose(file); } free(archive);
  push_completion_locked(r, j);
  event_locked(r, "job_finished", j->id); save_locked(r); pthread_cond_broadcast(&r->cv);
  hook_enqueue(r, "job_finished", job_json_string(j));
  pthread_mutex_unlock(&r->mu); cst_tool_result_free(&result); return NULL;
}
static int job_start_internal(cst_runtime_t *r, const char *kind, const char *resource,
                              int interruptible, int background, int timeout_ms,
                              cst_job_fn fn, void *data, cst_job_free_fn destroy,
                              char *id, size_t n, int model_silent,
                              int stream_artifact) {
  if (!r || !fn) return -1;
  pthread_mutex_lock(&r->mu); int slot = -1;
  if (!r->closing && !r->paused) for (int i = 0; i < JOBS; i++) if (!r->jobs[i].created) { slot = i; break; }
  if (slot < 0 && !r->closing && !r->paused) for (int i = 0; i < JOBS; i++) if (r->jobs[i].finished) {
    job_t *old = &r->jobs[i];
    if (!old->joined) pthread_join(old->thread, NULL);
    free(old->output); cst_buf_free(&old->live); memset(old, 0, sizeof(*old)); slot = i; break;
  }
  if (slot < 0) { pthread_mutex_unlock(&r->mu); return -1; }
  job_t *j = &r->jobs[slot]; j->runtime = r; j->created = 1; j->revision = r->revision;
  j->run = fn; j->data = data; j->destroy = destroy; j->interruptible = interruptible;
  j->background = background != 0;
  j->model_silent = model_silent != 0;
  j->stream_artifact = stream_artifact != 0;
  j->timeout_ms = timeout_ms > 0 ? timeout_ms : 0;
  snprintf(j->id, sizeof(j->id), "job-%lu-%lu", r->revision, r->sequence + 1);
  snprintf(j->kind, sizeof(j->kind), "%s", kind); snprintf(j->resource, sizeof(j->resource), "%s", resource ? resource : "");
  j->workspace_exclusive = !strcmp(j->resource, "workspace");
  snprintf(j->status, sizeof(j->status), "queued");
  if (os_thread_create(&j->thread, job_main, j) != 0) { memset(j, 0, sizeof(*j)); pthread_mutex_unlock(&r->mu); return -1; }
  snprintf(id, n, "%s", j->id); event_locked(r, "job_queued", j->id); save_locked(r);
  hook_enqueue(r, "job_queued", job_json_string(j));
  pthread_mutex_unlock(&r->mu); return 0;
}
int cst_job_start_ex(cst_runtime_t *r, const char *kind, const char *resource,
                     int interruptible, int background, int timeout_ms,
                     cst_job_fn fn, void *data, cst_job_free_fn destroy,
                     char *id, size_t n) {
  return job_start_internal(r, kind, resource, interruptible, background,
                            timeout_ms, fn, data, destroy, id, n, 0, 0);
}
int cst_job_start(cst_runtime_t *r, const char *kind, const char *resource, int interruptible,
                  cst_job_fn fn, void *data, cst_job_free_fn destroy, char *id, size_t n) {
  return cst_job_start_ex(r, kind, resource, interruptible, 0, 0, fn, data,
                          destroy, id, n);
}
static void deadline_ms(struct timespec *t, int ms) {
  clock_gettime(CLOCK_REALTIME, t); t->tv_sec += ms / 1000; t->tv_nsec += (ms % 1000) * 1000000L;
  if (t->tv_nsec >= 1000000000L) { t->tv_sec++; t->tv_nsec -= 1000000000L; }
}
char *cst_job_read(cst_runtime_t *r, const char *id, int ms) {
  if (!r) return NULL;
  pthread_mutex_lock(&r->mu); job_t *j = NULL;
  for (int i = 0; i < JOBS; i++) if (r->jobs[i].created && !strcmp(r->jobs[i].id, id)) j = &r->jobs[i];
  if (ms > 30000) ms = 30000;
  struct timespec until; deadline_ms(&until, ms > 0 ? ms : 0);
  while (j && !j->finished && ms > 0) {
    if (pthread_cond_timedwait(&r->cv, &r->mu, &until)) break;
    if (strcmp(j->id, id)) j = NULL;
  }
  cJSON *o = j ? job_json(j) : NULL; char *s = o ? cJSON_PrintUnformatted(o) : NULL; cJSON_Delete(o);
  pthread_mutex_unlock(&r->mu);
  unsigned long rev, seq; int end = 0;
  if (!s && sscanf(id, "job-%lu-%lu%n", &rev, &seq, &end) == 2 && !id[end]) {
    char path[OS_PATH_MAX + 64]; snprintf(path, sizeof(path), "%s.%s.json", r->path, id);
    FILE *f = fopen(path, "rb");
    if (f) { cst_buf_t b = {0}; char buf[4096]; size_t bytes; while (b.len < 65536 && (bytes = fread(buf, 1, sizeof(buf), f))) cst_buf_append(&b, buf, bytes); fclose(f); s = cst_buf_steal(&b); }
  }
  return s;
}
int cst_job_cancel(cst_runtime_t *r, const char *id, int force, const char *source) {
  if (!r) return -1;
  pthread_mutex_lock(&r->mu); int rc = -1;
  for (int i = 0; i < JOBS; i++) {
    job_t *j = &r->jobs[i]; if (!j->created || j->finished || strcmp(j->id, id)) continue;
    snprintf(j->cause, sizeof(j->cause), "%s", source);
    /* Same escalation as cancel_locked: the first cancel protects a running
     * job, a second one releases it (it did not stop, so it is hung). */
    if (j->interruptible || force || !strcmp(j->status, "queued") ||
        j->protected_ms > 0) {
      j->cancel = 1;
    } else {
      protect_locked(j);
    }
    event_locked(r, "job_cancel_requested", id); rc = 0;
  }
  if (rc == 0)
    pthread_cond_broadcast(&r->cv);
  pthread_mutex_unlock(&r->mu); return rc;
}
int cst_runtime_wait(cst_runtime_t *r, int ms) {
  if (!r) return 0;
  struct timespec until; deadline_ms(&until, ms);
  pthread_mutex_lock(&r->mu); pthread_cond_timedwait(&r->cv, &r->mu, &until); pthread_mutex_unlock(&r->mu);
  return cst_runtime_jobs_pending(r);
}
static int take_ring(cst_job_completion_t *ring, int *nn,
                     cst_job_completion_t *out, int max) {
  int n = *nn < max ? *nn : max;
  if (n > 0)
    memcpy(out, ring, (size_t)n * sizeof(out[0]));
  if (n < *nn)
    memmove(ring, ring + n, (size_t)(*nn - n) * sizeof(ring[0]));
  *nn -= n;
  return n;
}
int cst_runtime_take_completions(cst_runtime_t *r, cst_job_completion_t *out,
                                 int max) {
  if (!r || !out || max <= 0)
    return 0;
  pthread_mutex_lock(&r->mu);
  int n = take_ring(r->completions, &r->ncompletions, out, max);
  pthread_mutex_unlock(&r->mu);
  return n;
}
int cst_runtime_take_dropped_completions(cst_runtime_t *r) {
  if (!r) return 0;
  pthread_mutex_lock(&r->mu);
  int d = r->completions_dropped;
  r->completions_dropped = 0;
  pthread_mutex_unlock(&r->mu);
  return d;
}
int cst_runtime_take_ui_completions(cst_runtime_t *r, cst_job_completion_t *out,
                                    int max) {
  if (!r || !out || max <= 0)
    return 0;
  pthread_mutex_lock(&r->mu);
  int n = take_ring(r->ui_completions, &r->nui_completions, out, max);
  pthread_mutex_unlock(&r->mu);
  return n;
}
int cst_runtime_job_output(cst_runtime_t *r, const char *job_id, long offset,
                           long limit, char **out, size_t *out_len,
                           size_t *total) {
  if (!r || !job_id || !job_id[0] || !out)
    return -1;
  *out = NULL;
  if (out_len) *out_len = 0;
  if (total) *total = 0;
  if (offset < 0) offset = 0;
  if (limit <= 0 || limit > 262144) limit = 65536;
  char path[OS_PATH_MAX + 64];
  snprintf(path, sizeof(path), "%s.%s", r->path, job_id);
  FILE *f = fopen(path, "rb");
  if (f) {
    long sz = 0;
    if (fseek(f, 0, SEEK_END) == 0) sz = ftell(f);
    if (sz < 0) sz = 0;
    if (total) *total = (size_t)sz;
    if (offset > sz) offset = sz;
    long want = limit < sz - offset ? limit : sz - offset;
    char *buf = malloc((size_t)want + 1);
    if (!buf) { fclose(f); return -1; }
    size_t got = 0;
    if (want > 0 && fseek(f, offset, SEEK_SET) == 0)
      got = fread(buf, 1, (size_t)want, f);
    fclose(f);
    buf[got] = 0;
    *out = buf;
    if (out_len) *out_len = got;
    return 0;
  }
  /* No artifact yet (very young job or zero-output job): fall back to the
   * in-memory copy while the slot is alive. */
  pthread_mutex_lock(&r->mu);
  for (int i = 0; i < JOBS; i++) {
    job_t *j = &r->jobs[i];
    if (!j->created || strcmp(j->id, job_id)) continue;
    int from_live = !(j->output && j->output[0]);
    const char *s = !from_live ? j->output
                       : (j->live.buf ? j->live.buf : (j->output ? j->output : ""));
    size_t len = strlen(s);
    /* live.buf holds only the last LIVE_CAP bytes of the stream, so its first
     * byte sits at absolute offset (output_bytes - len), not 0. */
    size_t base_off = (from_live && j->output_bytes > len) ? j->output_bytes - len : 0;
    size_t end_off = base_off + len;
    if (total) *total = end_off;
    size_t want = 0;
    size_t src_off = 0;
    if ((size_t)offset >= base_off && (size_t)offset < end_off) {
      src_off = (size_t)offset - base_off;
      want = (size_t)limit < end_off - (size_t)offset ? (size_t)limit : end_off - (size_t)offset;
    }
    char *buf = malloc(want + 1);
    if (!buf) { pthread_mutex_unlock(&r->mu); return -1; }
    if (want) memcpy(buf, s + src_off, want);
    buf[want] = 0;
    *out = buf;
    if (out_len) *out_len = want;
    pthread_mutex_unlock(&r->mu);
    return 0;
  }
  pthread_mutex_unlock(&r->mu);
  return -1;
}
void cst_runtime_close(cst_runtime_t *r) {
  if (!r) return;
  pthread_mutex_lock(&r->mu); r->closing = 1; cancel_locked(r, "shutdown", 1); pthread_cond_broadcast(&r->cv); pthread_mutex_unlock(&r->mu);
  pthread_mutex_lock(&r->hook_mu); pthread_cond_broadcast(&r->hook_cv); pthread_mutex_unlock(&r->hook_mu);
  if (r->hook_started) pthread_join(r->hook_thread, NULL);
  if (r->watchdog_started) pthread_join(r->watchdog, NULL);
  for (int i = 0; i < JOBS; i++) { if (r->jobs[i].created && !r->jobs[i].joined) pthread_join(r->jobs[i].thread, NULL); free(r->jobs[i].output); cst_buf_free(&r->jobs[i].live); }
  for (int i = 0; i < EVENTS; i++) free(r->events[i]);
  for (int i = 0; i < r->nhistory; i++) free(r->history[i]);
  free(r->goal); free(r->steering); free(r->summary);
  pthread_cond_destroy(&r->hook_cv); pthread_mutex_destroy(&r->hook_mu);
  pthread_cond_destroy(&r->cv); pthread_mutex_destroy(&r->mu); free(r);
}

static const char *argument(const ctl_tool_call_t *c, const char *name) {
  for (int i = 0; i < c->nargs; i++) if (!strcmp(c->args[i].key, name)) return c->args[i].value;
  return "";
}
typedef struct { char root[OS_PATH_MAX]; char *cmd; int sandbox, timeout; } shell_job_t;
static int shell_run(void *data, volatile int *cancel, cst_tool_result_t *out) {
  shell_job_t *s = data; os_set_cancel_flag(cancel); os_set_run_timeout(s->timeout);
  os_run_result_t r = {0};
  int rc = s->sandbox ? cst_sandbox_run_shell(s->root, s->cmd, 512 * 1024, &r)
                      : os_run_shell_c(s->root, s->cmd, 512 * 1024, &r);
  out->exit_code = r.exit_code; out->out = r.out; out->out_len = r.out_len; r.out = NULL;
  os_run_result_free(&r); return rc;
}
static void shell_free(void *data) { shell_job_t *s = data; free(s->cmd); free(s); }
int cst_runtime_shell(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c, cst_tool_result_t *out) {
  const cst_agent_config_t *cfg = cst_agent_config(ctx->agent);
  shell_job_t *s = calloc(1, sizeof(*s)); if (!s) return -1;
  const char *command = argument(c, "cmd"); if (!*command) command = argument(c, "command");
  if (!*command) { free(s); out->out = strdup("error: empty shell command"); out->out_len = strlen(out->out); out->exit_code = 1; return 0; }
  snprintf(s->root, sizeof(s->root), "%s", ctx->workspace_root); s->cmd = strdup(command);
  s->sandbox = ctx->sandbox; s->timeout = os_get_run_timeout();
  /* Unknown external side effects are protected. Explicit workspace jobs
   * and sandboxed commands can be interrupted at an instruction change. */
  int interruptible = s->sandbox || !strcmp(argument(c, "effect"), "workspace");
  if (strstr(command, "fastboot") || strstr(command, "adb ") || strstr(command, "flash")) interruptible = 0;
  int background = !strcmp(argument(c, "background"), "true") ||
                   !strcmp(argument(c, "background"), "1");
  /* Foreground shell calls block until the command finishes. Default to a
   * generous 10-minute timeout so a hung child cannot wedge the turn forever;
   * explicit timeout_ms/timeout_s (or SHELL_TIMEOUT env) override it. */
  int timeout_ms = 600000;
  const char *tms = argument(c, "timeout_ms");
  const char *ts = argument(c, "timeout_s");
  if (*tms && atoi(tms) > 0)
    timeout_ms = atoi(tms);
  else if (*ts && atoi(ts) > 0)
    timeout_ms = atoi(ts) * 1000;
  else {
    const char *env_s = hermit_getenv("SHELL_TIMEOUT");
    if (env_s && atoi(env_s) > 0)
      timeout_ms = atoi(env_s) * 1000;
  }
  s->timeout = (timeout_ms + 999) / 1000;
  char id[32];
  /* No implicit workspace lock: jobs run concurrently unless the caller names
   * an explicit resource (or the `workspace` sentinel for exclusive access).
   * Synchronous foreground calls return their own result, so they must not
   * also push a model completion ring entry. */
  const char *resource = argument(c, "resource");
  if (job_start_internal(cfg->runtime, "shell", resource, interruptible, background,
                         timeout_ms, shell_run, s, shell_free, id, sizeof(id),
                         !background, 1)) {
    int paused = 0;
    cst_runtime_flags(cfg->runtime, NULL, NULL, &paused);
    shell_free(s);
    out->exit_code = paused ? 130 : 1;
    out->out = strdup(paused ? "error: task runtime is paused; shell job was not started"
                             : "error: shell job was not started (scheduler full or runtime closed)");
    out->out_len = out->out ? strlen(out->out) : 0;
    return -1;
  }
  if (background) {
    char *snap = cst_job_read(cfg->runtime, id, 0);
    out->out = snap ? snap : strdup("error: job snapshot unavailable");
    out->out_len = out->out ? strlen(out->out) : 0;
    out->exit_code = snap ? 0 : 1;
    return 0;
  }
  double deadline = os_now_ms() + (double)timeout_ms + 30000.0;
  int user_cancel = 0;
  double cancel_deadline = 0;
  for (;;) {
    if (!user_cancel && ctx->cancel_flag && *ctx->cancel_flag) {
      user_cancel = 1;
      cancel_deadline = os_now_ms() + 5000.0;
      cst_job_cancel(cfg->runtime, id, 1 /* force: kill process group now */, "user");
    }
    char *text = cst_job_read(cfg->runtime, id, 500);
    cJSON *j = text ? cJSON_Parse(text) : NULL;
    const char *state = j ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "status")) : NULL;
    int done = state && (!strcmp(state, "completed") || !strcmp(state, "failed") || !strcmp(state, "cancelled"));
    int timed_out = j && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "timed_out"));
    int code = 1;
    size_t streamed_bytes = 0;
    cst_buf_t body = {0};
    if (done) {
      const cJSON *ex = cJSON_GetObjectItemCaseSensitive(j, "exit_code");
      code = cJSON_IsNumber(ex) ? ex->valueint : 1;
      pthread_mutex_lock(&cfg->runtime->mu);
      for (int i = 0; i < JOBS; i++) if (!strcmp(cfg->runtime->jobs[i].id, id)) {
        const char *full = (cfg->runtime->jobs[i].output && cfg->runtime->jobs[i].output[0])
                               ? cfg->runtime->jobs[i].output
                               : cfg->runtime->jobs[i].live.buf;
        if (full)
          cst_buf_append(&body, full, strlen(full));
        streamed_bytes = cfg->runtime->jobs[i].output_bytes;
        break;
      }
      pthread_mutex_unlock(&cfg->runtime->mu);
    }
    cJSON_Delete(j);
    free(text);
    int cancel_timeout = user_cancel && os_now_ms() > cancel_deadline;
    if (done || os_now_ms() > deadline || cancel_timeout) {
      if (!done && !user_cancel) {
        /* Watchdog fallback: release a wedged worker and report timeout. */
        timed_out = 1;
        pthread_mutex_lock(&cfg->runtime->mu);
        for (int i = 0; i < JOBS; i++) if (!strcmp(cfg->runtime->jobs[i].id, id)) {
          cfg->runtime->jobs[i].timed_out = 1;
          cfg->runtime->jobs[i].cancel = 1;
        }
        pthread_mutex_unlock(&cfg->runtime->mu);
      }
      if (user_cancel) {
        cst_buf_puts(&body, "\n[cst: cancelled by user]\n");
        code = 130;
      } else if (timed_out) {
        cst_buf_printf(&body, "\n[cst: command timed out after %ds and was killed (exit 124)]\n",
                       timeout_ms / 1000);
        code = 124;
      }
      if (streamed_bytes > body.len ||
          (body.buf && strstr(body.buf, "output truncated"))) {
        cst_buf_printf(&body,
                       "\n[cst: full output saved; read byte ranges with evidence_read using evidence_id=\"%s\"]\n",
                       id);
      }
      out->out_len = body.len;
      out->out = body.buf ? cst_buf_steal(&body) : strdup("");
      out->exit_code = code;
      cst_buf_free(&body);
      return 0;
    }
  }
}
static int runtime_tool(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c, cst_tool_result_t *out, void *ud) {
  (void)ud;
  const cst_agent_config_t *cfg = ctx->agent ? cst_agent_config(ctx->agent) : NULL;
  cst_runtime_t *r = cfg ? cfg->runtime : NULL;
  char *text = NULL; int code = 0;
  if (!r) { text = strdup("error: no task runtime"); code = 1; }
  else if (!strcmp(c->name, "task_state")) text = cst_runtime_json(r);
  else if (!strcmp(c->name, "job_read") || !strcmp(c->name, "job_wait")) {
    text = cst_job_read(r, argument(c, "job_id"), !strcmp(c->name, "job_wait") ? 30000 : 0);
    if (!text) { text = strdup("error: unknown job_id"); code = 1; }
  } else if (!strcmp(c->name, "job_cancel")) {
    if (!strcmp(argument(c, "force"), "true")) {
      out->out = strdup("error: forced interruption requires the user's job control, not a model decision"); out->out_len = strlen(out->out); out->exit_code = 1; return 0;
    }
    int crc = cst_job_cancel(r, argument(c, "job_id"), 0, "agent_request");
    code = crc != 0;
    text = strdup(code ? "error: active job not found" : "cancellation requested; check job status");
  } else if (!strcmp(c->name, "evidence_read")) {
    const char *id = argument(c, "evidence_id");
    if (!id || !*id) id = argument(c, "job_id");
    long offset = atol(argument(c, "offset")), limit = atol(argument(c, "limit"));
    if (offset < 0) offset = 0;
    if (limit < 1 || limit > 8192) limit = 8192;
    char *data = NULL;
    size_t got = 0, total = 0;
    cst_buf_t b = {0};
    if (cst_runtime_job_output(r, id, offset, limit, &data, &got, &total) != 0) {
      cst_buf_printf(&b, "error: evidence unavailable (id=%s)", id);
      code = 1;
    } else if (got == 0 && (size_t)offset >= total) {
      cst_buf_printf(&b, "[cst: end of data (offset %ld >= total %zu bytes)]\n",
                     offset, total);
    } else {
      cst_buf_printf(&b, "[cst offset=%ld bytes=%zu total=%zu next_offset=%zu]\n",
                     offset, got, total, (size_t)offset + got);
      if (got) cst_buf_append(&b, data, got);
    }
    free(data);
    size_t blen = b.len;
    out->out = b.buf ? cst_buf_steal(&b) : strdup("");
    out->out_len = out->out ? blen : 0;
    out->exit_code = code;
    cst_buf_free(&b);
    return 0;
  } else if (!strcmp(c->name, "task_finish")) {
    char err[256];
    code = cst_runtime_finish(r, argument(c, "status"), argument(c, "summary"),
                             !strcmp(argument(c, "action"), "true"), err, sizeof(err)) != 0;
    text = code ? strdup(err) : cst_runtime_json(r);
  }
  out->out = text ? text : strdup("error: invalid runtime operation");
  out->out_len = out->out ? strlen(out->out) : 0; out->exit_code = code; return 0;
}
int cst_runtime_register_tools(void) {
  const char *names[] = {"task_state", "job_read", "job_wait", "job_cancel", "task_finish", "evidence_read"};
  const char *desc[] = {
    "Read the authoritative task constraints, revision, job states and evidence. Do not infer permissions from old conversation.",
    "Read a job result without consuming it; output includes running/completed/failed and cancellation source.",
    "Wait up to 30 seconds for one background job result. Prefer waiting for the [cst] Background jobs finished notice over repeated polling.",
    "Request cancellation of a background job. Protected external operations keep running unless force=true (force requires explicit user authorization).",
    "Mark the task completed/partial/blocked/cancelled with summary and action (whether file-changing or command actions ran). Do not call it just to finish normally; a plain final answer closes the task.",
    "Read retained full tool or job output by evidence_id (an evidence-... id or a job-... id, also accepted as job_id), using byte offset and limit. Use after a truncated result instead of re-running the command."
  };
  const char *schemas[] = {
    "{\"type\":\"object\",\"properties\":{}}",
    "{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\"}},\"required\":[\"job_id\"]}",
    "{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\"}},\"required\":[\"job_id\"]}",
    "{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\"},\"force\":{\"type\":\"boolean\"}},\"required\":[\"job_id\"]}",
    "{\"type\":\"object\",\"properties\":{\"status\":{\"type\":\"string\",\"enum\":[\"completed\",\"partial\",\"blocked\",\"cancelled\"]},\"summary\":{\"type\":\"string\"},\"action\":{\"type\":\"boolean\",\"description\":\"true if file edits or shell commands were run; tool evidence is required for completed\"}},\"required\":[\"status\",\"summary\",\"action\"]}",
    "{\"type\":\"object\",\"properties\":{\"evidence_id\":{\"type\":\"string\",\"description\":\"evidence-... id, or job-... id to read job output\"},\"job_id\":{\"type\":\"string\",\"description\":\"alias of evidence_id for job output\"},\"offset\":{\"type\":\"integer\",\"minimum\":0},\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":8192}}}"
  };
  for (int i = 0; i < 6; i++) if (!cst_tool_find(names[i])) {
    cst_tool_def_t d = {0}; d.name = names[i]; d.desc = desc[i]; d.schema_json = schemas[i];
    d.perm = CST_TP_META; d.run_ex = runtime_tool; d.owner = "builtin:runtime";
    if (cst_tool_register(&d)) return -1;
  }
  return 0;
}
