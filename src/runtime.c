#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "cst_runtime.h"
#include "cst_tools.h"
#include "cst_sandbox.h"
#include "cst_util.h"
#include "os_compat.h"
#include "cJSON.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define JOBS 64
#define EVENTS 128
#define COMPLETIONS 32
typedef struct {
  struct cst_runtime *runtime;
  pthread_t thread;
  int created, finished, joined, interruptible, exit_code;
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
  cst_job_completion_t completions[COMPLETIONS];
  int ncompletions;
  /* Separate fan-out so TUI can show lines without racing the agent drain. */
  cst_job_completion_t ui_completions[COMPLETIONS];
  int nui_completions;
};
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

static void ring_push(cst_job_completion_t *ring, int *n, job_t *j) {
  if (*n >= COMPLETIONS) {
    memmove(ring, ring + 1, (COMPLETIONS - 1) * sizeof(ring[0]));
    *n = COMPLETIONS - 1;
  }
  fill_completion(&ring[(*n)++], j);
}

static void push_completion_locked(cst_runtime_t *r, job_t *j) {
  ring_push(r->completions, &r->ncompletions, j);
  ring_push(r->ui_completions, &r->nui_completions, j);
}

static cJSON *job_json(job_t *j) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "job_id", j->id);
  cJSON_AddStringToObject(o, "kind", j->kind);
  cJSON_AddStringToObject(o, "status", j->status);
  cJSON_AddStringToObject(o, "cancel_source", j->cause);
  cJSON_AddStringToObject(o, "resource", j->resource);
  cJSON_AddBoolToObject(o, "interruptible", j->interruptible);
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
  const char *out = j->output ? j->output : j->live.buf ? j->live.buf : "";
  size_t full = strlen(out);
  size_t len = full;
  if (len > 8192) len = cst_utf8_floor(out, 8192);
  cJSON_AddItemToObject(o, "output", cJSON_CreateStringReference(""));
  char *snippet = malloc(len + 1);
  if (snippet) { memcpy(snippet, out, len); snippet[len] = 0; cJSON_ReplaceItemInObject(o, "output", cJSON_CreateString(snippet)); free(snippet); }
  cJSON_AddBoolToObject(o, "truncated", full > len);
  char summary[200];
  job_tail_summary(out, summary, sizeof(summary));
  if (summary[0])
    cJSON_AddStringToObject(o, "summary", summary);
  return o;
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
  cJSON *jobs = cJSON_AddArrayToObject(o, "jobs");
  for (int i = 0; i < JOBS; i++) if (r->jobs[i].created)
    cJSON_AddItemToArray(jobs, job_json(&r->jobs[i]));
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
cst_runtime_t *cst_runtime_open(const char *session) {
  cst_runtime_t *r = calloc(1, sizeof(*r));
  if (!r) return NULL;
  pthread_mutex_init(&r->mu, NULL); pthread_cond_init(&r->cv, NULL);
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
        unsigned long saved_rev, saved_seq; int end = 0;
        if (sscanf(job->id, "job-%lu-%lu%n", &saved_rev, &saved_seq, &end) == 2 && !job->id[end]) {
          char artifact[OS_PATH_MAX + 64]; snprintf(artifact, sizeof(artifact), "%s.%s", r->path, job->id);
          FILE *full = fopen(artifact, "rb");
          if (full) {
            cst_buf_t output = {0}; char chunk[4096]; size_t bytes;
            while (output.len < 512 * 1024 && (bytes = fread(chunk, 1, sizeof(chunk), full))) cst_buf_append(&output, chunk, bytes);
            fclose(full); free(job->output); job->output = cst_buf_steal(&output);
          }
        }
        v = cJSON_GetObjectItemCaseSensitive(j, "status");
        snprintf(job->status, sizeof(job->status), "%s", cJSON_IsString(v) ? v->valuestring : "interrupted");
        if (!strcmp(job->status, "running") || !strcmp(job->status, "queued") || !strcmp(job->status, "running_protected")) snprintf(job->status, sizeof(job->status), "interrupted");
        break;
      }
    }
    cJSON_Delete(o);
  }
  return r;
}
unsigned long cst_runtime_revision(cst_runtime_t *r) {
  if (!r) return 0;
  pthread_mutex_lock(&r->mu); unsigned long v = r->revision; pthread_mutex_unlock(&r->mu); return v;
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
int cst_runtime_controls(cst_runtime_t *r, int ro, int delegate, int paused) {
  if (!r) return -1;
  pthread_mutex_lock(&r->mu); r->revision++;
  if (ro >= 0) r->readonly = !!ro;
  if (delegate >= 0) r->delegation = !!delegate;
  if (paused >= 0) r->paused = !!paused;
  cancel_locked(r, "control_changed", 0); event_locked(r, "controls", "updated"); save_locked(r); pthread_mutex_unlock(&r->mu); return 0;
}
int cst_runtime_check(cst_runtime_t *r, unsigned long v, int mutating, int delegate) {
  if (!r) return 1;
  pthread_mutex_lock(&r->mu);
  int ok = !r->closing && !r->paused && (!v || v == r->revision) && !(mutating && r->readonly) && !(delegate && !r->delegation);
  pthread_mutex_unlock(&r->mu); return ok;
}
char *cst_runtime_evidence(cst_runtime_t *r, const char *tool, int code, const char *out, int mutating) {
  if (!r) return NULL;
  pthread_mutex_lock(&r->mu); r->evidence++; if (code) r->failures++; else if (mutating) r->mutations++;
  if (mutating) r->last_failure = code != 0;
  char detail[256]; snprintf(detail, sizeof(detail), "%s exit=%d", tool, code);
  event_locked(r, "evidence", detail);
  char ref[96], path[OS_PATH_MAX + 128];
  snprintf(ref, sizeof(ref), "evidence-%lu-%d", r->revision, r->evidence);
  snprintf(path, sizeof(path), "%s.%s", r->path, ref);
  FILE *f = fopen(path, "wb"); if (f) { fputs(out ? out : "", f); fclose(f); }
  pthread_mutex_unlock(&r->mu); return f ? strdup(ref) : NULL;
}
int cst_runtime_jobs_pending(cst_runtime_t *r) {
  if (!r) return 0;
  int n = 0; pthread_mutex_lock(&r->mu);
  for (int i = 0; i < JOBS; i++) n += r->jobs[i].created && !r->jobs[i].finished;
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
int cst_runtime_current_jobs_pending(cst_runtime_t *r) {
  if (!r) return 0;
  int n = 0; pthread_mutex_lock(&r->mu);
  for (int i = 0; i < JOBS; i++) n += r->jobs[i].created && !r->jobs[i].finished && r->jobs[i].revision == r->revision;
  pthread_mutex_unlock(&r->mu); return n;
}
int cst_runtime_finish(cst_runtime_t *r, const char *status, const char *summary, int action, char *err, size_t n) {
  if (!r) return 0;
  if (strcmp(status, "completed") && strcmp(status, "partial") && strcmp(status, "blocked") && strcmp(status, "cancelled")) { snprintf(err, n, "invalid task status"); return -1; }
  pthread_mutex_lock(&r->mu);
  if (!strcmp(status, "completed") && (!strcmp(r->status, "partial") || !strcmp(r->status, "blocked") || !strcmp(r->status, "cancelled"))) {
    pthread_mutex_unlock(&r->mu); return 0;
  }
  int pending = 0; for (int i = 0; i < JOBS; i++) pending += r->jobs[i].created && !r->jobs[i].finished;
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
static void job_output(const char *data, size_t n, void *p) {
  job_t *j = p; cst_runtime_t *r = j->runtime;
  pthread_mutex_lock(&r->mu);
  if (n > 8192) { data += n - 8192; n = 8192; }
  if (j->live.len + n > 8192) {
    size_t drop = j->live.len + n - 8192;
    memmove(j->live.buf, j->live.buf + drop, j->live.len - drop);
    j->live.len -= drop; j->live.buf[j->live.len] = 0;
  }
  cst_buf_append(&j->live, data, n);
  event_locked(r, "job_output", j->id); pthread_mutex_unlock(&r->mu);
}
static void *job_main(void *p) {
  job_t *j = p; cst_runtime_t *r = j->runtime;
  pthread_mutex_lock(&r->mu);
  while (!j->cancel && !r->closing && conflict_locked(j)) pthread_cond_wait(&r->cv, &r->mu);
  int cancelled = j->cancel || r->closing;
  snprintf(j->status, sizeof(j->status), "%s", cancelled ? "cancelled" : "running");
  j->started_ms = os_now_ms();
  j->started_wall_ms = os_wall_ms();
  event_locked(r, "job_started", j->id);
  save_locked(r); /* persist start time for trajectory/job_read after reload */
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
  if (j->revision == r->revision) r->last_failure = j->exit_code != 0;
  j->output = result.out ? result.out : strdup(""); result.out = NULL;
  char artifact[OS_PATH_MAX + 64]; snprintf(artifact, sizeof(artifact), "%s.%s", r->path, j->id);
  FILE *file = fopen(artifact, "wb"); if (file) { fputs(j->output ? j->output : "", file); fclose(file); }
  j->finished = 1;
  j->finished_ms = os_now_ms();
  j->ended_wall_ms = os_wall_ms();
  if (j->ended_wall_ms < j->started_wall_ms)
    j->ended_wall_ms = j->started_wall_ms;
  if (j->exit_code == 124 && !j->cause[0]) snprintf(j->cause, sizeof(j->cause), "timeout");
  snprintf(j->status, sizeof(j->status), "%s", j->exit_code == 130 ? "cancelled" : j->exit_code ? "failed" : "completed");
  snprintf(artifact, sizeof(artifact), "%s.%s.json", r->path, j->id);
  cJSON *archived = job_json(j); char *archive = cJSON_PrintUnformatted(archived); cJSON_Delete(archived);
  file = archive ? fopen(artifact, "wb") : NULL; if (file) { fputs(archive, file); fclose(file); } free(archive);
  push_completion_locked(r, j);
  event_locked(r, "job_finished", j->id); save_locked(r); pthread_cond_broadcast(&r->cv);
  pthread_mutex_unlock(&r->mu); cst_tool_result_free(&result); return NULL;
}
int cst_job_start(cst_runtime_t *r, const char *kind, const char *resource, int interruptible,
                  cst_job_fn fn, void *data, cst_job_free_fn destroy, char *id, size_t n) {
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
  snprintf(j->id, sizeof(j->id), "job-%lu-%lu", r->revision, r->sequence + 1);
  snprintf(j->kind, sizeof(j->kind), "%s", kind); snprintf(j->resource, sizeof(j->resource), "%s", resource ? resource : "");
  snprintf(j->status, sizeof(j->status), "queued");
  if (pthread_create(&j->thread, NULL, job_main, j) != 0) { memset(j, 0, sizeof(*j)); pthread_mutex_unlock(&r->mu); return -1; }
  snprintf(id, n, "%s", j->id); event_locked(r, "job_queued", j->id); save_locked(r); pthread_mutex_unlock(&r->mu); return 0;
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
int cst_runtime_take_ui_completions(cst_runtime_t *r, cst_job_completion_t *out,
                                    int max) {
  if (!r || !out || max <= 0)
    return 0;
  pthread_mutex_lock(&r->mu);
  int n = take_ring(r->ui_completions, &r->nui_completions, out, max);
  pthread_mutex_unlock(&r->mu);
  return n;
}
void cst_runtime_close(cst_runtime_t *r) {
  if (!r) return;
  pthread_mutex_lock(&r->mu); r->closing = 1; cancel_locked(r, "shutdown", 1); pthread_cond_broadcast(&r->cv); pthread_mutex_unlock(&r->mu);
  for (int i = 0; i < JOBS; i++) { if (r->jobs[i].created && !r->jobs[i].joined) pthread_join(r->jobs[i].thread, NULL); free(r->jobs[i].output); cst_buf_free(&r->jobs[i].live); }
  for (int i = 0; i < EVENTS; i++) free(r->events[i]);
  free(r->goal); free(r->steering); free(r->summary);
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
  char id[32];
  const char *resource = argument(c, "resource");
  if (!*resource) resource = interruptible ? ctx->workspace_root : "*";
  if (cst_job_start(cfg->runtime, "shell", resource, interruptible, shell_run, s, shell_free, id, sizeof(id))) { shell_free(s); return -1; }
  char *text = cst_job_read(cfg->runtime, id, 250);
  cJSON *j = text ? cJSON_Parse(text) : NULL;
  const char *state = j ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "status")) : NULL;
  if (state && (!strcmp(state, "completed") || !strcmp(state, "failed") || !strcmp(state, "cancelled"))) {
    const cJSON *body = cJSON_GetObjectItemCaseSensitive(j, "output");
    out->out = strdup(cJSON_IsString(body) ? body->valuestring : "");
    pthread_mutex_lock(&cfg->runtime->mu);
    for (int i = 0; i < JOBS; i++) if (!strcmp(cfg->runtime->jobs[i].id, id) && cfg->runtime->jobs[i].output) {
      free(out->out); out->out = strdup(cfg->runtime->jobs[i].output); break;
    }
    pthread_mutex_unlock(&cfg->runtime->mu);
    {
      const cJSON *ex = cJSON_GetObjectItemCaseSensitive(j, "exit_code");
      out->exit_code = cJSON_IsNumber(ex) ? ex->valueint : 1;
    }
    free(text);
  } else { out->out = text; out->exit_code = 0; }
  cJSON_Delete(j); out->out_len = out->out ? strlen(out->out) : 0; return 0;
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
    long offset = atol(argument(c, "offset")), limit = atol(argument(c, "limit"));
    if (offset < 0) offset = 0;
    if (limit < 1 || limit > 16384) limit = 8192;
    cst_buf_t b = {0};
    int found = 0;
    pthread_mutex_lock(&r->mu);
    for (int i = 0; i < JOBS; i++) if (r->jobs[i].created && !strcmp(r->jobs[i].id, id)) {
      found = 1;
      const char *s = r->jobs[i].output ? r->jobs[i].output : r->jobs[i].live.buf;
      size_t len = s ? strlen(s) : 0;
      if ((size_t)offset < len) cst_buf_append(&b, s + offset, len - (size_t)offset > (size_t)limit ? (size_t)limit : len - (size_t)offset);
    }
    pthread_mutex_unlock(&r->mu);
    unsigned long rev; int number, end = 0;
    int valid_evidence = sscanf(id, "evidence-%lu-%d%n", &rev, &number, &end) == 2 && !id[end] && number > 0;
    unsigned long seq; end = 0;
    int valid_job = sscanf(id, "job-%lu-%lu%n", &rev, &seq, &end) == 2 && !id[end];
    if (valid_evidence || (!found && valid_job)) {
      found = 1;
      char path[OS_PATH_MAX + 128]; snprintf(path, sizeof(path), "%s.%s", r->path, id);
      FILE *f = fopen(path, "rb");
      if (f) { if (!fseek(f, offset, SEEK_SET)) { char buf[16384]; size_t n = fread(buf, 1, (size_t)limit, f); cst_buf_append(&b, buf, n); } fclose(f); }
      else code = 1;
    }
    if (!found) code = 1;
    text = cst_buf_steal(&b); if (!text) text = strdup(code ? "error: evidence unavailable" : "");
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
    "Wait up to 30 seconds for a job result. Prefer this to repeated polling; the runtime also waits for pending jobs before finalizing.",
    "Request cancellation of a job. Protected external operations keep running unless force=true is explicitly authorized by the user.",
    "Finish the task with completed/partial/blocked/cancelled, summary and action flag. Action completion requires tool evidence; running jobs must finish first.",
    "Read retained full tool/job output by evidence_id or job ID, using byte offset and limit. Use after a truncated result instead of re-running the command."
  };
  const char *schemas[] = {
    "{\"type\":\"object\",\"properties\":{}}",
    "{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\"}},\"required\":[\"job_id\"]}",
    "{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\"}},\"required\":[\"job_id\"]}",
    "{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\"},\"force\":{\"type\":\"boolean\"}},\"required\":[\"job_id\"]}",
    "{\"type\":\"object\",\"properties\":{\"status\":{\"type\":\"string\",\"enum\":[\"completed\",\"partial\",\"blocked\",\"cancelled\"]},\"summary\":{\"type\":\"string\"},\"action\":{\"type\":\"boolean\"}},\"required\":[\"status\",\"summary\",\"action\"]}",
    "{\"type\":\"object\",\"properties\":{\"evidence_id\":{\"type\":\"string\"},\"offset\":{\"type\":\"integer\",\"minimum\":0},\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":16384}},\"required\":[\"evidence_id\"]}"
  };
  for (int i = 0; i < 6; i++) if (!cst_tool_find(names[i])) {
    cst_tool_def_t d = {0}; d.name = names[i]; d.desc = desc[i]; d.schema_json = schemas[i];
    d.perm = CST_TP_META; d.run_ex = runtime_tool; d.owner = "builtin:runtime";
    if (cst_tool_register(&d)) return -1;
  }
  return 0;
}
