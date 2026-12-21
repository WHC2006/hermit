#define _POSIX_C_SOURCE 200809L
#include "cst_runtime.h"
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
int main(void) {
  char dir[2048], path[4096], error[256], id[64];
  assert(!test_tmpdir(dir, sizeof(dir), "runtime"));
  snprintf(path, sizeof(path), "%s/session", dir);
  cst_runtime_t *r = cst_runtime_open(path); assert(r);
  unsigned long rev = cst_runtime_begin(r, "test execution");
  assert(cst_runtime_check(r, rev, 1, 1));
  assert(cst_runtime_finish(r, "completed", "unsupported claim", 1, error, sizeof(error)));
  char *ref = cst_runtime_evidence(r, "read_file", 0, "actual evidence", 0);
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
  test_rmrf(dir);
  puts("test_runtime: OK"); return 0;
}
