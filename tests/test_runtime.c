#define _POSIX_C_SOURCE 200809L
#include "cst_agent.h"
#include "cJSON.h"
#include "cst_runtime.h"
#include "cst_tools.h"
#include "cst_worktree.h"
#include "cst_test_util.h"
#include "os_compat.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
static pthread_mutex_t probe_mu = PTHREAD_MUTEX_INITIALIZER;
static int active, peak;
static int work(void *p, volatile int *cancel, cst_tool_result_t *out) {
  (void)p;
  os_observe_output("live output", 11);
  struct timespec delay = {0, 1000000};
  for (int i = 0; i < 30 && !*cancel; i++) nanosleep(&delay, NULL);
  out->out = strdup("verified job output"); out->out_len = strlen(out->out);
  out->exit_code = *cancel ? 130 : 0; return 0;
}
static int locked_work(void *p, volatile int *cancel, cst_tool_result_t *out) {
  pthread_mutex_lock(&probe_mu); active++; if (active > peak) peak = active; pthread_mutex_unlock(&probe_mu);
  int rc = work(p, cancel, out);
  pthread_mutex_lock(&probe_mu); active--; pthread_mutex_unlock(&probe_mu); return rc;
}
static int instant(void *p, volatile int *cancel, cst_tool_result_t *out) {
  (void)p; (void)cancel; out->out = strdup("archived output"); out->out_len = strlen(out->out); return 0;
}
/* A job that behaves like a real uninterruptible shell command: it polls
 * its cancel flag (os_run_shell_c does exactly this and kills the process
 * group) and returns 130 when the flag arrives. It times out after 5s so a
 * regression fails the test instead of hanging it. */
static int hung_work(void *p, volatile int *cancel, cst_tool_result_t *out) {
  (void)p;
  for (int i = 0; i < 1000 && !*cancel; i++) {
    struct timespec nap = {0, 5 * 1000 * 1000};
    nanosleep(&nap, NULL);
  }
  int stopped = *cancel;
  out->out = strdup(stopped ? "cancelled" : "timed out");
  out->out_len = strlen(out->out);
  out->exit_code = stopped ? 130 : 124;
  return 0;
}
/* Runs to a failed exit even if cancel raced after the side effect. */
static int fail_then_note_cancel(void *p, volatile int *cancel, cst_tool_result_t *out) {
  (void)p;
  out->out = strdup("command failed"); out->out_len = strlen(out->out);
  out->exit_code = 7;
  if (cancel) *cancel = 1; /* late cancel must not rewrite exit 7 → 130 */
  return 0;
}
typedef struct {
  pthread_mutex_t mu;
  int queued, started, output, finished;
} ev_cap_t;
static void capture_event(const char *type, const char *json, void *ud) {
  ev_cap_t *c = ud;
  (void)json;
  pthread_mutex_lock(&c->mu);
  if (!strcmp(type, "job_queued")) c->queued++;
  else if (!strcmp(type, "job_started")) c->started++;
  else if (!strcmp(type, "job_output")) c->output++;
  else if (!strcmp(type, "job_finished")) c->finished++;
  pthread_mutex_unlock(&c->mu);
}

static void write_text(const char *dir, const char *name, const char *text) {
  char p[8192]; assert(!os_path_join(p, sizeof(p), dir, name));
  FILE *f = fopen(p, "wb"); assert(f); assert(fputs(text, f) >= 0); assert(!fclose(f));
}
static char *shell(const char *dir, const char *cmd) {
  os_run_result_t out = {0}; assert(!os_run_shell_c(dir, cmd, 65536, &out));
  assert(!out.exit_code); char *s = out.out; out.out = NULL; os_run_result_free(&out); return s;
}
static int slow_job(void *p, volatile int *cancel, cst_tool_result_t *out) {
  (void)p;
  for (int i = 0; i < 100 && !*cancel; i++) {
    struct timespec nap = {0, 5 * 1000 * 1000};
    nanosleep(&nap, NULL);
  }
  out->out = strdup(*cancel ? "stopped" : "slow-done");
  out->out_len = strlen(out->out);
  out->exit_code = *cancel ? 130 : 0;
  return 0;
}

static void runtime_json_counters(cst_runtime_t *r, int *ev, int *fails) {
  char *js = cst_runtime_json(r);
  cJSON *j = js ? cJSON_Parse(js) : NULL;
  const cJSON *e = j ? cJSON_GetObjectItemCaseSensitive(j, "evidence_count") : NULL;
  const cJSON *f = j ? cJSON_GetObjectItemCaseSensitive(j, "failed_tools") : NULL;
  if (ev) *ev = cJSON_IsNumber(e) ? e->valueint : -1;
  if (fails) *fails = cJSON_IsNumber(f) ? f->valueint : -1;
  cJSON_Delete(j);
  free(js);
}

static void test_wp4_runtime(const char *dir) {
  char path[4096], error[256];
  char *s = NULL;
  snprintf(path, sizeof(path), "%s/session-wp4-ev", dir);
  cst_runtime_t *r = cst_runtime_open(path);
  assert(r);
  cst_runtime_begin(r, "wp4 evidence");
  char raw4[4] = {'a', 0, 'b', 'c'};
  char *ref = cst_runtime_evidence(r, "run_shell", 0, raw4, 4, 1);
  assert(ref);
  char fpath[8192];
  snprintf(fpath, sizeof(fpath), "%s.task-v2.json.%s", path, ref);
  FILE *f = fopen(fpath, "rb");
  assert(f);
  char got[16] = {0};
  size_t gn = fread(got, 1, sizeof(got), f);
  fclose(f);
  assert(gn == 4 && !memcmp(got, raw4, 4));
  free(ref);

  /* exit 130 (user cancel) never increments failures or poisons last_failure. */
  ref = cst_runtime_evidence(r, "run_shell", 130, "killed", 6, 1);
  assert(ref);
  free(ref);
  int ev = 0, fails = 0;
  runtime_json_counters(r, &ev, &fails);
  assert(ev == 2 && fails == 0);
  assert(!cst_runtime_finish(r, "completed", "cancel is not failure", 1, error,
                             sizeof(error)));

  /* A failed mutating evidence poisons last_failure until a success clears it,
   * and a later 130 must NOT clear or raise it wrongly. */
  ref = cst_runtime_evidence(r, "write_file", 7, "bad", 3, 1);
  assert(ref); free(ref);
  assert(cst_runtime_finish(r, "completed", "must fail", 1, error, sizeof(error)));
  ref = cst_runtime_evidence(r, "write_file", 0, "ok", 2, 1);
  assert(ref); free(ref);
  ref = cst_runtime_evidence(r, "write_file", 130, "cancel", 6, 1);
  assert(ref); free(ref);
  assert(!cst_runtime_finish(r, "completed", "recovered", 1, error, sizeof(error)));
  cst_runtime_close(r);

  /* Large runtime shell output keeps full streamed artifact on disk. */
  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", dir);
  char sess[4096];
  snprintf(sess, sizeof(sess), "%s/wp4-agent.jsonl", dir);
  snprintf(cfg.session_path, sizeof(cfg.session_path), "%s", sess);
  snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:1/v1");
  snprintf(cfg.model, sizeof(cfg.model), "mock");
  snprintf(cfg.provider, sizeof(cfg.provider), "openai");
  cfg.protocol = CST_PROTO_NATIVE_EOS;
  cfg.headless = 1;
  cst_agent_t *ca = cst_agent_create(&cfg);
  assert(ca);
  cst_tool_ctx_t sctx;
  memset(&sctx, 0, sizeof(sctx));
  sctx.workspace_root = dir;
  sctx.agent = ca;
  sctx.compact = 1;
  ctl_tool_call_t c;
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "run_shell");
  c.nargs = 1;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "cmd");
  c.args[0].value = "i=0; while [ $i -lt 60000 ]; do printf '0123456789\\n'; i=$((i+1)); done";
  c.args[0].value_len = strlen(c.args[0].value);
  cst_tool_result_t sr;
  memset(&sr, 0, sizeof(sr));
  assert(!cst_tool_run(&sctx, &c, &sr));
  assert(sr.exit_code == 0 && sr.out && strstr(sr.out, "full output saved"));
  const char *idp = strstr(sr.out, "evidence_id=\"");
  assert(idp);
  idp += strlen("evidence_id=\"");
  char jid[64];
  const char *q = strchr(idp, '"');
  assert(q && (size_t)(q - idp) < sizeof(jid));
  memcpy(jid, idp, (size_t)(q - idp));
  jid[q - idp] = 0;

  cst_runtime_t *rt = cst_agent_config(ca)->runtime;
  char *slice = NULL;
  size_t slen = 0, total = 0;
  assert(!cst_runtime_job_output(rt, jid, 0, 64, &slice, &slen, &total));
  assert(slen == 64 && total == 660000 && !memcmp(slice, "0123456789\n0123456789\n", 22));
  free(slice);
  slice = NULL;
  assert(!cst_runtime_job_output(rt, jid, 659989, 11, &slice, &slen, &total));
  assert(slen == 11 && !memcmp(slice, "0123456789\n", 11));
  free(slice);

  char jsn_path[8192];
  snprintf(jsn_path, sizeof(jsn_path), "%s.task-v2.json.%s", sess, jid);
  /* Verify disk size == output_bytes via cst_job_read and file ftell. */
  FILE *af = fopen(jsn_path, "rb");
  assert(af);
  assert(fseek(af, 0, SEEK_END) == 0);
  long fsz = ftell(af);
  fclose(af);
  assert(fsz == 660000);
  char *jread = cst_job_read(rt, jid, 1000);
  assert(jread && strstr(jread, "\"output_bytes\":660000"));
  free(jread);

  /* evidence_read byte ranges + EOF + unknown id. */
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "evidence_read");
  c.nargs = 3;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "evidence_id");
  c.args[0].value = jid;
  c.args[0].value_len = strlen(jid);
  snprintf(c.args[1].key, sizeof(c.args[1].key), "offset");
  c.args[1].value = "659989";
  c.args[1].value_len = strlen(c.args[1].value);
  snprintf(c.args[2].key, sizeof(c.args[2].key), "limit");
  c.args[2].value = "11";
  c.args[2].value_len = strlen(c.args[2].value);
  memset(&sr, 0, sizeof(sr));
  assert(!cst_tool_run(&sctx, &c, &sr));
  assert(sr.exit_code == 0 && sr.out);
  const char *nl = strstr(sr.out, "]\n");
  assert(nl && !strcmp(nl + 2, "0123456789\n"));
  cst_tool_result_free(&sr);

  c.args[1].value = "700000";
  c.args[1].value_len = strlen(c.args[1].value);
  memset(&sr, 0, sizeof(sr));
  assert(!cst_tool_run(&sctx, &c, &sr));
  assert(sr.exit_code == 0 && sr.out && strstr(sr.out, "end of data"));
  cst_tool_result_free(&sr);

  c.nargs = 1;
  c.args[0].value = "no-such-evidence-id";
  c.args[0].value_len = strlen(c.args[0].value);
  memset(&sr, 0, sizeof(sr));
  assert(!cst_tool_run(&sctx, &c, &sr));
  assert(sr.exit_code == 1 && sr.out && strstr(sr.out, "error: evidence unavailable"));
  cst_tool_result_free(&sr);
  cst_agent_destroy(ca);

  /* Pause holds queueing but never kills running jobs or taints finished ones. */
  snprintf(path, sizeof(path), "%s/session-wp4-pause", dir);
  r = cst_runtime_open(path);
  assert(r);
  cst_runtime_begin(r, "wp4 pause");
  char done_id[64], run_id[64], extra_id[64];
  assert(!cst_job_start(r, "read", "", 1, instant, NULL, NULL, done_id, sizeof(done_id)));
  s = cst_job_read(r, done_id, 2000); assert(s && strstr(s, "completed")); free(s);
  assert(!cst_job_start(r, "read", "", 1, slow_job, NULL, NULL, run_id, sizeof(run_id)));
  for (int i = 0; i < 100; i++) {
    s = cst_job_read(r, run_id, 1);
    int running = s && strstr(s, "\"status\":\"running\"");
    free(s);
    if (running) break;
  }
  assert(!cst_runtime_controls(r, -1, -1, 1));
  s = cst_job_read(r, run_id, 0); assert(s && strstr(s, "\"status\":\"running\"")); free(s);
  s = cst_job_read(r, done_id, 0); assert(s && strstr(s, "\"status\":\"completed\"")); free(s);
  assert(cst_job_start(r, "read", "", 1, instant, NULL, NULL, extra_id, sizeof(extra_id)));
  assert(!cst_runtime_controls(r, -1, -1, 0));
  s = cst_job_read(r, run_id, 3000); assert(s && strstr(s, "\"status\":\"completed\"")); free(s);
  cst_runtime_close(r);

  /* Completion ring overflow reports dropped count exactly once. */
  snprintf(path, sizeof(path), "%s/session-wp4-ring", dir);
  r = cst_runtime_open(path);
  assert(r);
  cst_runtime_begin(r, "wp4 ring");
  ev_cap_t evcap = {0};
  pthread_mutex_init(&evcap.mu, NULL);
  cst_runtime_set_event_hook(r, capture_event, &evcap);
  for (int i = 0; i < 140; i++) {
    char rid[64];
    int started = 0;
    for (int tries = 0; tries < 5000 && !started; tries++) {
      if (!cst_job_start(r, "read", "", 1, instant, NULL, NULL, rid, sizeof(rid)))
        started = 1;
      else {
        struct timespec nap = {0, 2 * 1000 * 1000};
        nanosleep(&nap, NULL);
      }
    }
    assert(started);
  }
  for (int i = 0; i < 500; i++) {
    pthread_mutex_lock(&evcap.mu);
    int fin = evcap.finished;
    pthread_mutex_unlock(&evcap.mu);
    if (fin >= 140) break;
    struct timespec nap = {0, 10 * 1000 * 1000};
    nanosleep(&nap, NULL);
  }
  cst_runtime_set_event_hook(r, NULL, NULL);
  pthread_mutex_destroy(&evcap.mu);
  int dropped = cst_runtime_take_dropped_completions(r);
  assert(dropped > 0);
  assert(cst_runtime_take_dropped_completions(r) == 0);
  cst_job_completion_t comps[50];
  int sum = 0, n;
  while ((n = cst_runtime_take_completions(r, comps, 50)) > 0) {
    assert(n <= 50);
    sum += n;
    assert(sum <= 128);
  }
  assert(sum == 140 - dropped && sum <= 128);
  cst_runtime_close(r);
}

static int file_exists(const char *p) {
  FILE *f = fopen(p, "rb");
  if (f) { fclose(f); return 1; }
  return 0;
}

static void test_wp5_worktrees(const char *dir) {
  char ws[4096], err5[256];
  snprintf(ws, sizeof(ws), "%s/wtrepo", dir);
  char *s = shell(dir, "mkdir -p wtrepo/src && cd wtrepo && git init -q && git config user.name Test && git config user.email test@localhost"); free(s);
  write_text(ws, "file.txt", "one\ntwo\nthree\n");
  write_text(ws, "other.c", "int other(void) { return 1; }\n");
  write_text(ws, "src/a.c", "seed\n");
  s = shell(ws, "git add file.txt other.c src/a.c && git commit -qm init"); free(s);

  assert(cst_worktree_path_allowed("[\"src/\"]", "src/a.c"));
  assert(cst_worktree_path_allowed("[\"src/\"]", "src/sub/a.c"));
  assert(!cst_worktree_path_allowed("[\"src/\"]", "src2/a.c"));
  assert(cst_worktree_path_allowed("[\"src\"]", "src/core.c"));

  /* Success integration removes worktree and all sidecars. */
  char wt[4096], side[4200];
  char *index0 = shell(ws, "git write-tree");
  assert(!cst_worktree_create(ws, "[\"file.txt\"]", wt, sizeof(wt), err5, sizeof(err5)));
  assert(cst_worktree_path_allowed("[\"file.txt\"]", "file.txt"));
  snprintf(side, sizeof(side), "%s/.agent/.gitignore", ws);
  assert(file_exists(side));
  char ftxt[OS_PATH_MAX + 64];
  snprintf(ftxt, sizeof(ftxt), "%s/file.txt", wt);
  write_text(wt, "file.txt", "one\ntwo\nworker-three\n");
  int code = 0;
  s = cst_worktree_diff(ws, wt, 1, &code);
  assert(!code && s && strstr(s, "integrated"));
  free(s);
  assert(access(wt, F_OK) != 0);
  snprintf(side, sizeof(side), "%s.scope.json", wt);
  assert(!file_exists(side));
  snprintf(side, sizeof(side), "%s.index", wt);
  assert(!file_exists(side));
  snprintf(side, sizeof(side), "%s.patch", wt);
  assert(!file_exists(side));
  char *index1 = shell(ws, "git write-tree");
  assert(!strcmp(index0, index1));
  free(index0); free(index1);
  s = shell(ws, "git diff -- file.txt");
  assert(strstr(s, "worker-three") != NULL); free(s);

  /* Conflict integration preserves worktree and .patch until explicit remove. */
  assert(!cst_worktree_create(ws, "[\"file.txt\"]", wt, sizeof(wt), err5, sizeof(err5)));
  write_text(wt, "file.txt", "worker-line\n");
  write_text(ws, "file.txt", "user-line\n");
  s = cst_worktree_diff(ws, wt, 1, &code);
  assert(code != 0);
  free(s);
  assert(file_exists(wt));
  snprintf(side, sizeof(side), "%s.patch", wt);
  assert(file_exists(side));
  assert(cst_worktree_remove(ws, wt) == 0);
  assert(!file_exists(wt));
  assert(!file_exists(side));
  assert(cst_worktree_remove(ws, "/tmp/not-a-worker-wt") == -1);

  /* Out-of-scope tracked edit: preview warns and returns scoped patch;
   * integrate refuses and leaves main workspace untouched. */
  assert(!cst_worktree_create(ws, "[\"file.txt\"]", wt, sizeof(wt), err5, sizeof(err5)));
  write_text(wt, "file.txt", "in-scope-edit\n");
  write_text(wt, "other.c", "int other(void) { return 999; }\n");
  s = cst_worktree_diff(ws, wt, 0, &code);
  assert(code == 0 && s && strstr(s, "warning:") && strstr(s, "other.c") &&
         strstr(s, "in-scope-edit") && !strstr(s, "return 999"));
  free(s);
  s = shell(ws, "cat other.c");
  assert(strstr(s, "return 1") != NULL); free(s);
  s = cst_worktree_diff(ws, wt, 1, &code);
  assert(code != 0 && s && strstr(s, "outside its declared scope"));
  free(s);
  assert(file_exists(wt));
  s = shell(ws, "cat other.c");
  assert(strstr(s, "return 1") != NULL); free(s);
  assert(cst_worktree_remove(ws, wt) == 0);
  assert(!file_exists(wt));
}

int main(void) {
  char dir[2048], path[4096], error[256], id[64];
  assert(!test_tmpdir(dir, sizeof(dir), "runtime"));
  snprintf(path, sizeof(path), "%s/session", dir);
  cst_runtime_t *r = cst_runtime_open(path); assert(r);
  unsigned long rev = cst_runtime_begin(r, "test execution");
  assert(cst_runtime_check(r, rev, 1, 1));
  assert(cst_runtime_finish(r, "completed", "unsupported claim", 1, error, sizeof(error)));
  char *ref = cst_runtime_evidence(r, "read_file", 0, "actual evidence",
                                   strlen("actual evidence"), 0);
  assert(ref); free(ref);
  assert(!cst_runtime_finish(r, "completed", "verified", 1, error, sizeof(error)));
  assert(!cst_runtime_steer(r, "only inspect, do not delegate", 1, 0));
  assert(!cst_runtime_check(r, rev, 0, 0));
  assert(!cst_runtime_check(r, 0, 1, 0));
  assert(!cst_runtime_check(r, 0, 0, 1));
  char *s = cst_runtime_take_steering(r); assert(s && strstr(s, "only inspect")); free(s);
  assert(!cst_runtime_take_steering(r));
  assert(!cst_runtime_controls(r, 0, 1, 0));
  cst_runtime_begin(r, "asynchronous work");
  assert(!cst_job_start(r, "read", "", 1, work, NULL, NULL, id, sizeof(id)));
  assert(cst_runtime_finish(r, "completed", "premature", 0, error, sizeof(error)));
  s = cst_job_read(r, id, 2000); assert(s && strstr(s, "completed") && strstr(s, "verified job output")); free(s);
  /* Dual completion rings: agent and UI drain independently. */
  {
    cst_job_completion_t comps[4], ui[4];
    int n = cst_runtime_take_completions(r, comps, 4);
    assert(n >= 1);
    assert(comps[0].id[0] && !strcmp(comps[0].status, "completed"));
    assert(strstr(comps[0].summary, "exit=") || comps[0].exit_code == 0);
    assert(cst_runtime_take_completions(r, comps, 4) == 0);
    int nu = cst_runtime_take_ui_completions(r, ui, 4);
    assert(nu >= 1 && !strcmp(ui[0].status, "completed"));
    assert(cst_runtime_take_ui_completions(r, ui, 4) == 0);
  }
  assert(!cst_job_start(r, "external", "device:test", 0, hung_work, NULL, NULL, id, sizeof(id)));
  /* Let the scheduler start the operation before requesting a safe stop. */
  for (int i = 0; i < 100; i++) {
    s = cst_job_read(r, id, 1); int running = s && strstr(s, "\"status\":\"running\""); free(s);
    if (running) break;
  }
  assert(!cst_job_cancel(r, id, 0, "user"));
  s = cst_job_read(r, id, 0); assert(s && strstr(s, "running_protected") && strstr(s, "user")); free(s);
  assert(!cst_runtime_steer(r, "inspect something else", -1, -1));
  assert(cst_runtime_jobs_pending(r) && !cst_runtime_current_jobs_pending(r));
  s = cst_runtime_take_steering(r); free(s);
  assert(!cst_job_cancel(r, id, 1, "user_force"));
  s = cst_job_read(r, id, 2000); assert(s && strstr(s, "cancelled") && strstr(s, "user_force")); free(s);
  assert(!cst_runtime_finish(r, "partial", "explicit partial", 0, error, sizeof(error)));
  assert(!cst_runtime_finish(r, "completed", "must not overwrite partial", 0, error, sizeof(error)));
  s = cst_runtime_json(r); assert(s && strstr(s, "explicit partial")); free(s);
  /* Pause sticks across reopen; begin() clears it so a new turn can run. */
  assert(!cst_runtime_controls(r, 0, 1, 1));
  cst_runtime_close(r);
  r = cst_runtime_open(path); assert(r);
  assert(!cst_runtime_check(r, 0, 1, 1));
  s = cst_job_read(r, id, 0); assert(s && strstr(s, "cancelled")); free(s);
  unsigned long next = cst_runtime_begin(r, "after pause");
  assert(cst_runtime_check(r, next, 1, 1));
  assert(!cst_job_start(r, "shell", "", 1, fail_then_note_cancel, NULL, NULL, id,
                        sizeof(id)));
  s = cst_job_read(r, id, 2000);
  assert(s && strstr(s, "\"status\":\"failed\"") && strstr(s, "\"exit_code\":7"));
  free(s);
  cst_runtime_close(r);
  write_text(dir, "session.task-v2.json", "{\"revision\":7,\"sequence\":1,\"saved_at\":2000,\"status\":\"running\",\"jobs\":[{\"job_id\":\"job-7-1\",\"status\":\"running\",\"kind\":\"external\",\"started_at\":1000}]}");
  r = cst_runtime_open(path); assert(r && !cst_runtime_jobs_pending(r));
  s = cst_job_read(r, "job-7-1", 0);
  assert(s && strstr(s, "interrupted") && strstr(s, "\"ended_at\":2000"));
  free(s);
  cst_runtime_begin(r, "resource locks");
  pthread_mutex_lock(&probe_mu); active = peak = 0; pthread_mutex_unlock(&probe_mu);
  char second[64];
  assert(!cst_job_start(r, "shell", "same-resource", 1, locked_work, NULL, NULL, id, sizeof(id)));
  assert(!cst_job_start(r, "shell", "same-resource", 1, locked_work, NULL, NULL, second, sizeof(second)));
  s = cst_job_read(r, id, 2000); free(s); s = cst_job_read(r, second, 2000); free(s);
  assert(peak == 1);
  char first[64] = "";
  for (int i = 0; i < 66; i++) {
    assert(!cst_job_start(r, "read", "", 1, instant, NULL, NULL, id, sizeof(id)));
    if (!i) snprintf(first, sizeof(first), "%s", id);
    s = cst_job_read(r, id, 2000); assert(s && strstr(s, "completed")); free(s);
  }
  s = cst_job_read(r, first, 0); assert(s && strstr(s, "archived output")); free(s);
  /* A still-queued job must be cancellable even when it declared itself
   * uninterruptible: it has not had its side effect yet. Before the fix the
   * cancel only flipped a flag for interruptible jobs, so a queued protected
   * job stayed asleep in job_main's wait loop forever -- its workspace stayed
   * busy and every later command queued behind it. */
  {
    char blocker[64], parked[64];
    /* Occupy the resource so `parked` cannot start. */
    assert(!cst_job_start(r, "shell", "wedge-test", 1, hung_work, NULL, NULL, blocker, sizeof(blocker)));
    assert(!cst_job_start(r, "external", "wedge-test", 0, work, NULL, NULL, parked, sizeof(parked)));
    s = cst_job_read(r, blocker, 1); free(s);
    /* `parked` is still waiting for the resource: cancel it. */
    assert(!cst_job_cancel(r, parked, 0, "user"));
    assert(!cst_job_cancel(r, blocker, 0, "user"));
    s = cst_job_read(r, parked, 5000);
    assert(s && (strstr(s, "\"status\":\"cancelled\"") || strstr(s, "\"status\":\"completed\"")));
    free(s);
    s = cst_job_read(r, blocker, 5000); free(s);
    /* The workspace must be free again. */
    for (int i = 0; i < 100 && cst_runtime_jobs_pending(r); i++) {
      struct timespec nap = {0, 50 * 1000 * 1000};
      nanosleep(&nap, NULL);
    }
    assert(!cst_runtime_jobs_pending(r));
    assert(!cst_runtime_resource_busy(r, "wedge-test"));
  }
  /* A hung non-interruptible job must not wedge the workspace forever.
   *
   * `hung_work` polls its cancel flag like a real shell command does. The
   * first cancel is refused (running_protected) -- that is the documented
   * protection for "rm -rf". But a job that is *still* running after a
   * refused cancel is hung, and nothing can use the workspace while it holds
   * the resource, so a second cancel has to release it. Before the fix there
   * was no second chance: the job stayed "running_protected" with
   * j->cancel == 0 forever, every later write was refused with "a job owns
   * this workspace", and the session was dead. */
  {
    char hung[64];
    assert(!cst_job_start(r, "external", "hung-resource", 0, hung_work,
                          NULL, NULL, hung, sizeof(hung)));
    /* Wait until it is actually running (not merely queued). */
    for (int i = 0; i < 200; i++) {
      s = cst_job_read(r, hung, 1);
      int running = s && strstr(s, "\"status\":\"running\"");
      free(s);
      if (running) break;
      struct timespec nap = {0, 5 * 1000 * 1000};
      nanosleep(&nap, NULL);
    }
    /* First cancel: refused, the job keeps its protection and its resource. */
    assert(!cst_job_cancel(r, hung, 0, "user"));
    s = cst_job_read(r, hung, 0);
    assert(s && strstr(s, "running_protected"));
    free(s);
    assert(cst_runtime_resource_busy(r, "hung-resource"));
    /* The refusal has to name the owner, or the model cannot free it. */
    {
      char owners[512];
      assert(cst_runtime_resource_owners(r, "hung-resource", owners,
                                         sizeof(owners)) >= 1);
      assert(strstr(owners, hung) && strstr(owners, "external") &&
             strstr(owners, "running"));
      assert(!cst_runtime_resource_owners(r, "no-such-resource", owners,
                                          sizeof(owners)));
      assert(!owners[0]);
    }
    /* Second cancel: the job did not stop, so it is hung -- release it. */
    assert(!cst_job_cancel(r, hung, 0, "user"));
    s = cst_job_read(r, hung, 5000);
    assert(s && strstr(s, "\"status\":\"cancelled\""));
    free(s);
    assert(!cst_runtime_resource_busy(r, "hung-resource"));
  }
  /* cst_runtime_wait() has to be a timed wait, never a completion wait: the
   * agent loop's bounded job-wait (JOB_WAIT_MS) loops on it with a deadline of
   * its own. If the runtime blocked until the job finished, a wedged job would
   * own the turn forever again -- the whole UI hung behind it. */
  {
    char slow[64];
    assert(!cst_job_start(r, "read", "", 1, hung_work, NULL, NULL, slow,
                          sizeof(slow)));
    double t0 = os_now_ms(), waited = 0;
    for (int i = 0; i < 10 && cst_runtime_current_jobs_pending(r); i++) {
      cst_runtime_wait(r, 20);
      waited = os_now_ms() - t0;
    }
    assert(cst_runtime_current_jobs_pending(r)); /* still running... */
    assert(waited < 1500);                       /* ...and we came back anyway */
    /* A running job reports its age (/task state and the visible-idle UI need
     * it to tell a slow job from a stuck one). */
    int saw_running_ms = 0;
    for (int i = 0; i < 200 && !saw_running_ms; i++) {
      s = cst_job_read(r, slow, 1);
      saw_running_ms = s && strstr(s, "\"running_ms\"");
      free(s);
      if (!saw_running_ms) {
        struct timespec nap = {0, 5 * 1000 * 1000};
        nanosleep(&nap, NULL);
      }
    }
    assert(saw_running_ms);
    assert(!cst_job_cancel(r, slow, 1, "test"));
    s = cst_job_read(r, slow, 5000);
    assert(s && strstr(s, "\"status\":\"cancelled\""));
    free(s);
  }
  /* A queued job is not a resource owner: it holds nothing yet and is waiting
   * for the same resource. Counting it as the owner both lied and deadlocked
   * the tool layer -- the queued job could not run while another job held the
   * resource, and every new call was refused because of the queued one. */
  {
    char holder[64], queued[64], owners[512];
    assert(!cst_job_start(r, "read", "owner-test", 1, hung_work, NULL, NULL,
                          holder, sizeof(holder)));
    for (int i = 0; i < 200; i++) {
      s = cst_job_read(r, holder, 1);
      int running = s && strstr(s, "\"status\":\"running\"");
      free(s);
      if (running)
        break;
      struct timespec nap = {0, 5 * 1000 * 1000};
      nanosleep(&nap, NULL);
    }
    assert(!cst_job_start(r, "read", "owner-test", 1, hung_work, NULL, NULL,
                          queued, sizeof(queued)));
    s = cst_job_read(r, queued, 0);
    assert(s && strstr(s, "\"status\":\"queued\""));
    free(s);
    assert(cst_runtime_resource_owners(r, "owner-test", owners,
                                       sizeof(owners)) == 1);
    assert(strstr(owners, holder) && !strstr(owners, queued));
    assert(!cst_job_cancel(r, holder, 1, "test"));
    assert(!cst_job_cancel(r, queued, 1, "test"));
    s = cst_job_read(r, queued, 5000); free(s);
    s = cst_job_read(r, holder, 5000); free(s);
  }
  cst_runtime_close(r);

  /* --- concurrency, background semantics, timeout, artifacts & history --- */
  {
    char path2[4096];
    snprintf(path2, sizeof(path2), "%s/session2", dir);
    cst_runtime_t *r2 = cst_runtime_open(path2); assert(r2);
    ev_cap_t ev; memset(&ev, 0, sizeof(ev)); pthread_mutex_init(&ev.mu, NULL);
    cst_runtime_set_event_hook(r2, capture_event, &ev);
    cst_runtime_begin(r2, "background semantics");

    /* No implicit workspace lock: two blank-resource jobs run concurrently. */
    pthread_mutex_lock(&probe_mu); active = peak = 0; pthread_mutex_unlock(&probe_mu);
    char a[64], b[64];
    assert(!cst_job_start(r2, "shell", "", 1, locked_work, NULL, NULL, a, sizeof(a)));
    assert(!cst_job_start(r2, "shell", "", 1, locked_work, NULL, NULL, b, sizeof(b)));
    s = cst_job_read(r2, a, 2000); free(s);
    s = cst_job_read(r2, b, 2000); free(s);
    assert(peak == 2);
    assert(cst_runtime_workspace_exclusive_owners(r2, error, sizeof(error)) == 0);

    /* Explicit resource=workspace is the only thing that gates file tools. */
    char excl[64];
    assert(!cst_job_start(r2, "shell", "workspace", 1, hung_work, NULL, NULL,
                          excl, sizeof(excl)));
    for (int i = 0; i < 200; i++) {
      s = cst_job_read(r2, excl, 1);
      int running = s && strstr(s, "\"status\":\"running\"");
      free(s);
      if (running) break;
      struct timespec nap = {0, 5 * 1000 * 1000}; nanosleep(&nap, NULL);
    }
    assert(cst_runtime_workspace_exclusive_owners(r2, error, sizeof(error)) == 1);
    assert(strstr(error, excl));
    assert(cst_runtime_resource_busy(r2, "workspace"));
    char other[64];
    assert(!cst_job_start(r2, "shell", "", 1, locked_work, NULL, NULL, other,
                          sizeof(other)));
    s = cst_job_read(r2, other, 2000);
    assert(s && strstr(s, "completed")); free(s);
    assert(!cst_job_cancel(r2, excl, 1, "test"));
    s = cst_job_read(r2, excl, 2000); free(s);
    assert(cst_runtime_workspace_exclusive_owners(r2, error, sizeof(error)) == 0);

    /* background=true never blocks turns or task_finish. */
    cst_runtime_begin(r2, "background finish");
    char bg[64], fg[64];
    assert(!cst_job_start_ex(r2, "shell", "", 1, 1, 0, hung_work, NULL, NULL,
                             bg, sizeof(bg)));
    for (int i = 0; i < 200; i++) {
      s = cst_job_read(r2, bg, 1);
      int running = s && strstr(s, "\"status\":\"running\"");
      free(s);
      if (running) break;
      struct timespec nap = {0, 5 * 1000 * 1000}; nanosleep(&nap, NULL);
    }
    assert(strstr(s = cst_runtime_json(r2), "\"background\":true"));
    free(s);
    assert(cst_runtime_jobs_pending(r2) == 1);
    assert(cst_runtime_blocking_jobs_pending(r2) == 0);
    assert(cst_runtime_current_jobs_pending(r2) == 0);
    assert(cst_runtime_finish(r2, "completed", "bg does not block", 0, error,
                              sizeof(error)) == 0);
    /* A fresh turn with a foreground job is still blocked by it. */
    cst_runtime_begin(r2, "foreground tracking");
    assert(!cst_job_start_ex(r2, "shell", "", 1, 0, 0, hung_work, NULL, NULL,
                             fg, sizeof(fg)));
    for (int i = 0; i < 200; i++) {
      s = cst_job_read(r2, fg, 1);
      int running = s && strstr(s, "\"status\":\"running\"");
      free(s);
      if (running) break;
      struct timespec nap = {0, 5 * 1000 * 1000}; nanosleep(&nap, NULL);
    }
    assert(cst_runtime_blocking_jobs_pending(r2) == 1);
    assert(cst_runtime_finish(r2, "completed", "fg blocks", 0, error,
                              sizeof(error)) == -1);

    /* Timeout is enforced by the runtime watchdog and marked timed_out. */
    char to[64];
    assert(!cst_job_start_ex(r2, "shell", "", 1, 0, 60, hung_work, NULL, NULL,
                             to, sizeof(to)));
    s = cst_job_read(r2, to, 3000);
    assert(s && strstr(s, "\"status\":\"failed\"") &&
           strstr(s, "\"timed_out\":true") && strstr(s, "\"exit_code\":124"));
    free(s);
    assert(!cst_job_cancel(r2, fg, 1, "test"));
    s = cst_job_read(r2, fg, 2000); free(s);
    assert(!cst_job_cancel(r2, bg, 1, "test"));
    s = cst_job_read(r2, bg, 2000); free(s);

    /* Streamed output artifacts are readable at byte offsets while/after run. */
    char st[64];
    assert(!cst_job_start(r2, "shell", "", 1, work, NULL, NULL, st, sizeof(st)));
    char *slice = NULL; size_t slen = 0, stotal = 0;
    int saw_live = 0;
    for (int i = 0; i < 100 && !saw_live; i++) {
      if (!cst_runtime_job_output(r2, st, 0, 5, &slice, &slen, &stotal) &&
          slice && slen == 5 && !memcmp(slice, "live ", 5)) {
        saw_live = 1;
      }
      free(slice); slice = NULL;
      if (!saw_live) { struct timespec nap = {0, 2 * 1000 * 1000}; nanosleep(&nap, NULL); }
    }
    assert(saw_live && stotal >= 11);
    s = cst_job_read(r2, st, 2000); free(s);
    /* Finished output overwrites the streamed artifact with the full result. */
    assert(!cst_runtime_job_output(r2, st, 0, 7, &slice, &slen, &stotal));
    assert(slen == 7 && !memcmp(slice, "verifie", 7));
    free(slice); slice = NULL;
    assert(!cst_runtime_job_output(r2, st, 1000, 7, &slice, &slen, &stotal));
    assert(slice && slen == 0 && stotal >= 11);
    free(slice);

    /* Event hook saw the lifecycle; callbacks arrive off the runtime lock. */
    for (int i = 0; i < 200 && !ev.finished; i++) {
      struct timespec nap = {0, 5 * 1000 * 1000}; nanosleep(&nap, NULL);
      pthread_mutex_lock(&ev.mu); int done = ev.finished; pthread_mutex_unlock(&ev.mu);
      if (done) break;
    }
    pthread_mutex_lock(&ev.mu);
    assert(ev.queued > 0 && ev.started > 0 && ev.output > 0 && ev.finished > 0);
    pthread_mutex_unlock(&ev.mu);

    /* History outlives hot-slot reuse and process restart, and artifacts stay
     * readable after reopening. */
    char first_hist[64] = "";
    for (int i = 0; i < 70; i++) {
      char hid[64];
      assert(!cst_job_start(r2, "read", "", 1, instant, NULL, NULL, hid, sizeof(hid)));
      if (!i) snprintf(first_hist, sizeof(first_hist), "%s", hid);
      s = cst_job_read(r2, hid, 2000); free(s);
    }
    cst_runtime_set_event_hook(r2, NULL, NULL);
    cst_runtime_close(r2);
    r2 = cst_runtime_open(path2); assert(r2);
    s = cst_runtime_json(r2);
    assert(s && strstr(s, "\"history\"") && strstr(s, first_hist));
    free(s);
    assert(!cst_runtime_job_output(r2, first_hist, 0, 100, &slice, &slen, &stotal));
    assert(slice && strstr(slice, "archived output"));
    free(slice);
    s = cst_job_read(r2, first_hist, 0); assert(s && strstr(s, "archived output")); free(s);
    cst_runtime_close(r2);
    pthread_mutex_destroy(&ev.mu);
  }
  assert(cst_worktree_path_allowed("[\"src\"]", "src/core.c"));
  assert(!cst_worktree_path_allowed("[\"src\"]", "other.c"));
  assert(!cst_worktree_path_allowed("[\".\"]", "../escape"));
  s = shell(dir, "git init -q && git config user.name Test && git config user.email test@localhost"); free(s);
  write_text(dir, "file.txt", "first\nmiddle\nlast\n");
  s = shell(dir, "git add file.txt && git commit -qm initial"); free(s);
  write_text(dir, "file.txt", "user staged\nmiddle\nlast\n");
  s = shell(dir, "git add file.txt"); free(s);
  char *index_before = shell(dir, "git write-tree");
  char wt[4096];
  assert(!cst_worktree_create(dir, "[\"file.txt\"]", wt, sizeof(wt), error, sizeof(error)));
  write_text(wt, "file.txt", "user staged\nmiddle\nworker edit\n");
  write_text(dir, "file.txt", "user newer\nmiddle\nlast\n");
  int code;
  s = cst_worktree_diff(dir, wt, 0, &code); assert(!code && strstr(s, "worker edit")); free(s);
  s = cst_worktree_diff(dir, wt, 1, &code); assert(!code); free(s);
  s = shell(dir, "git write-tree"); assert(!strcmp(s, index_before)); free(s); free(index_before);
  s = shell(dir, "git diff -- file.txt"); assert(strstr(s, "user newer") && strstr(s, "worker edit")); free(s);
  /* Conflicting integration must preserve the user's bytes. */
  assert(!cst_worktree_create(dir, "[\"file.txt\"]", wt, sizeof(wt), error, sizeof(error)));
  write_text(wt, "file.txt", "worker conflict\nmiddle\nworker edit\n");
  write_text(dir, "file.txt", "user conflict\nmiddle\nworker edit\n");
  s = cst_worktree_diff(dir, wt, 1, &code); assert(code && strstr(s, "conflict")); free(s);
  s = shell(dir, "git diff -- file.txt"); assert(strstr(s, "user conflict") && !strstr(s, "<<<<<<<")); free(s);
  test_wp4_runtime(dir);
  test_wp5_worktrees(dir);
  test_rmrf(dir);
  puts("test_runtime: OK"); return 0;
}
