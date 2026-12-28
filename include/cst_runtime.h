#ifndef CST_RUNTIME_H
#define CST_RUNTIME_H
#include "cst_agent.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct cst_runtime cst_runtime_t;
typedef int (*cst_job_fn)(void *data, volatile int *cancel, cst_tool_result_t *result);
typedef void (*cst_job_free_fn)(void *data);
/* One finished job ready for TUI / next-turn agent notes. */
typedef struct cst_job_completion {
  char id[32];
  char kind[24];
  char status[32]; /* completed | failed | cancelled */
  char summary[200];
  int exit_code;
  long ms;
} cst_job_completion_t;

/* Runtime job lifecycle events for live front ends (WebUI SSE). Called
 * outside the runtime mutex with a JSON object string: `job_queued`,
 * `job_started` and `job_finished` carry the job snapshot; `job_output`
 * carries {job_id, data(base64), offset, bytes, background}. */
typedef void (*cst_runtime_event_fn)(const char *type, const char *json,
                                     void *ud);

cst_runtime_t *cst_runtime_open(const char *session_path);
void cst_runtime_close(cst_runtime_t *r);
void cst_runtime_set_event_hook(cst_runtime_t *r, cst_runtime_event_fn fn,
                                void *ud);
unsigned long cst_runtime_begin(cst_runtime_t *r, const char *goal);
unsigned long cst_runtime_revision(cst_runtime_t *r);
int cst_runtime_steer(cst_runtime_t *r, const char *message, int readonly, int delegation);
char *cst_runtime_take_steering(cst_runtime_t *r);
int cst_runtime_controls(cst_runtime_t *r, int readonly, int delegation, int paused);
void cst_runtime_flags(cst_runtime_t *r, int *readonly, int *delegation, int *paused);
int cst_runtime_check(cst_runtime_t *r, unsigned long revision, int mutating, int delegate);
void cst_runtime_cancel(cst_runtime_t *r, const char *source, int force);
char *cst_runtime_evidence(cst_runtime_t *r, const char *tool, int exit_code,
                           const char *output, size_t output_len, int mutating);
int cst_runtime_finish(cst_runtime_t *r, const char *status, const char *summary,
                        int action, char *err, size_t err_sz);
char *cst_runtime_json(cst_runtime_t *r);
int cst_job_start(cst_runtime_t *r, const char *kind, const char *resource,
                  int interruptible, cst_job_fn fn, void *data,
                  cst_job_free_fn destroy, char *id, size_t id_sz);
/* Same as cst_job_start with explicit background/timeout controls.
 * background=1 jobs run immediately (subject only to explicit resource
 * conflicts) and never block a turn or task_finish. timeout_ms>0 arms a
 * wall-clock timeout that cancels the job and marks it timed_out. */
int cst_job_start_ex(cst_runtime_t *r, const char *kind, const char *resource,
                     int interruptible, int background, int timeout_ms,
                     cst_job_fn fn, void *data, cst_job_free_fn destroy,
                     char *id, size_t id_sz);
/* Waits at most timeout_ms; output is a JSON snapshot, not a destructive read. */
char *cst_job_read(cst_runtime_t *r, const char *id, int timeout_ms);
int cst_job_cancel(cst_runtime_t *r, const char *id, int force, const char *source);
int cst_runtime_jobs_pending(cst_runtime_t *r);
/* Foreground/background split: background jobs do not block turns,
 * task_finish, session switches or worktree integration. */
int cst_runtime_blocking_jobs_pending(cst_runtime_t *r);
int cst_runtime_current_jobs_pending(cst_runtime_t *r);
int cst_runtime_resource_busy(cst_runtime_t *r, const char *resource);
/* Same test, but names the blocking jobs ("job-3-7(shell,running,45s), …") so
 * a refusal can tell the model what to inspect or cancel. */
int cst_runtime_resource_owners(cst_runtime_t *r, const char *resource,
                                char *dst, size_t dst_sz);
/* Only jobs that explicitly asked for `resource=workspace`: ordinary shell
 * jobs no longer lock the workspace, so file tools are gated only by these. */
int cst_runtime_workspace_exclusive_owners(cst_runtime_t *r, char *dst,
                                           size_t dst_sz);
int cst_runtime_wait(cst_runtime_t *r, int timeout_ms);
/* Read a byte range of a job's persisted output artifact (works for running
 * and historical jobs). Returns 0 on success; *total is the full byte size. */
int cst_runtime_job_output(cst_runtime_t *r, const char *job_id, long offset,
                           long limit, char **out, size_t *out_len,
                           size_t *total);
/* Drain finished-job reports for the agent loop (destructive). */
int cst_runtime_take_completions(cst_runtime_t *r, cst_job_completion_t *out,
                                 int max);
/* Count of model completion notices dropped because the ring was full since
 * the last call; reading it resets the counter to 0. */
int cst_runtime_take_dropped_completions(cst_runtime_t *r);
/* Drain the UI fan-out queue (destructive; independent of take_completions). */
int cst_runtime_take_ui_completions(cst_runtime_t *r, cst_job_completion_t *out,
                                    int max);
/* Model tools, shared by every front end. */
int cst_runtime_register_tools(void);
struct cst_tool_ctx;
int cst_runtime_shell(const struct cst_tool_ctx *ctx, const ctl_tool_call_t *call,
                       cst_tool_result_t *result);
#ifdef __cplusplus
}
#endif
#endif
