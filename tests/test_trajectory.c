#define _POSIX_C_SOURCE 200809L

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_trajectory.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int nfail;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static const char *CALLS1 =
    "[{\"id\":\"c1\",\"type\":\"function\",\"function\":{"
    "\"name\":\"run_shell\",\"arguments\":\"{\\\"command\\\":\\\"ls\\\"}\"}},"
    "{\"id\":\"c2\",\"type\":\"function\",\"function\":{"
    "\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\\\"a.c\\\"}\"}}]";
static const char *CALLS2 =
    "[{\"id\":\"c3\",\"type\":\"function\",\"function\":{"
    "\"name\":\"run_shell\",\"arguments\":\"{\\\"command\\\":\\\"false\\\"}\"}}]";

static void append(cst_session_t *s, cst_role_t role, const char *content,
                   const char *reasoning, const char *tid, const char *tname,
                   const char *tc, const char *meta,
                   const cst_attachment_t *att) {
  cst_message_t m;
  memset(&m, 0, sizeof(m));
  m.role = role;
  m.content = (char *)content;
  m.reasoning = (char *)reasoning;
  if (tid)
    snprintf(m.tool_call_id, sizeof(m.tool_call_id), "%s", tid);
  if (tname)
    snprintf(m.tool_name, sizeof(m.tool_name), "%s", tname);
  m.tool_calls_json = (char *)tc;
  m.meta_json = (char *)meta;
  if (att) {
    m.attach = (cst_attachment_t *)att;
    m.nattach = 1;
  }
  EXPECT(cst_session_append(s, &m) == 0, "append");
}

static const cJSON *rec_by_id(const cJSON *turns, const char *id) {
  const cJSON *t;
  cJSON_ArrayForEach(t, turns) {
    const cJSON *recs = cJSON_GetObjectItemCaseSensitive(t, "records");
    const cJSON *r;
    cJSON_ArrayForEach(r, recs) {
      const cJSON *rid = cJSON_GetObjectItemCaseSensitive(r, "id");
      if (cJSON_IsString(rid) && strcmp(rid->valuestring, id) == 0) return r;
    }
  }
  return NULL;
}

static const cJSON *req_by_step(const cJSON *reqs, int turn, int step) {
  const cJSON *r;
  cJSON_ArrayForEach(r, reqs) {
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(r, "turn");
    const cJSON *s = cJSON_GetObjectItemCaseSensitive(r, "step");
    if (cJSON_IsNumber(t) && cJSON_IsNumber(s) &&
        (int)t->valuedouble == turn && (int)s->valuedouble == step)
      return r;
  }
  return NULL;
}

static int num_eq(const cJSON *o, const char *key, double want) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
  if (!cJSON_IsNumber(v))
    return 0;
  double got = v->valuedouble;
  double d = got - want;
  if (d < 0)
    d = -d;
  return d < 0.001;
}

static void write_metrics(const char *path) {
  FILE *fp = fopen(path, "wb");
  EXPECT(fp != NULL, "open metrics");
  if (!fp)
    return;
  fputs("{\"type\":\"step\",\"turn\":1,\"step\":0,\"started_at\":1100,"
        "\"ended_at\":1900,\"duration_ms\":800,\"ttft_ms\":200,"
        "\"model\":\"deepseek-chat\",\"protocol\":\"native\",\"ok\":true,"
        "\"finish_reason\":\"stop\",\"prompt_tokens\":100,"
        "\"completion_tokens\":20,\"cached_tokens\":40,"
        "\"cache_miss_tokens\":60,\"reasoning_tokens\":5,\"cost\":0.01}\n",
        fp);
  fputs("{\"type\":\"call\",\"turn\":1,\"step\":0,\"id\":\"c1\","
        "\"name\":\"run_shell\",\"status\":\"ok\",\"exit\":0,"
        "\"t_exec_start\":250,\"t_exec_end\":550}\n",
        fp);
  fputs("{\"type\":\"call\",\"turn\":1,\"step\":0,\"id\":\"c2\","
        "\"name\":\"read_file\",\"status\":\"ok\",\"exit\":0,"
        "\"duration_ms\":50}\n",
        fp);
  fputs("{\"type\":\"turn\",\"turn\":1,\"started_at\":1000,"
        "\"ended_at\":2500,\"duration_ms\":1500,\"rc\":0}\n",
        fp);
  fputs("{\"type\":\"step\",\"turn\":1,\"step\":1,\"started_at\":1900,"
        "\"ended_at\":2400,\"duration_ms\":500,\"ttft_ms\":100,"
        "\"model\":\"deepseek-chat\",\"protocol\":\"native\",\"ok\":false,"
        "\"finish_reason\":\"length\",\"error\":\"boom\","
        "\"prompt_tokens\":120,\"completion_tokens\":10,\"cached_tokens\":0,"
        "\"cache_miss_tokens\":120,\"reasoning_tokens\":0}\n",
        fp);
  fputs("{\"type\":\"call\",\"turn\":1,\"step\":1,\"id\":\"c3\","
        "\"name\":\"run_shell\",\"status\":\"error\",\"exit\":2,"
        "\"duration_ms\":120}\n",
        fp);
  fputs("{\"type\":\"step\",\"turn\":2,\"step\":0,\"started_at\":3100,"
        "\"ended_at\":3500,\"duration_ms\":400,"
        "\"model\":\"deepseek-chat\",\"protocol\":\"native\",\"ok\":true,"
        "\"finish_reason\":\"stop\",\"prompt_tokens\":50,"
        "\"completion_tokens\":5,\"cached_tokens\":0,"
        "\"cache_miss_tokens\":50,\"reasoning_tokens\":0}\n",
        fp);
  fputs("{\"type\":\"turn\",\"turn\":2,\"started_at\":3000,"
        "\"ended_at\":3600,\"duration_ms\":600,\"rc\":0}\n",
        fp);
  fclose(fp);
}

static void write_jobs(const char *session_path) {
  char path[1400];
  snprintf(path, sizeof(path), "%s.task-v2.json", session_path);
  FILE *fp = fopen(path, "wb");
  EXPECT(fp != NULL, "open task state");
  if (!fp)
    return;
  fputs("{\"version\":2,\"jobs\":["
        "{\"job_id\":\"job-1-2\",\"kind\":\"shell\",\"status\":\"completed\","
        "\"resource\":\"*\",\"exit_code\":0,\"started_at\":1500,"
        "\"ended_at\":2600,\"duration_ms\":1100,\"output\":\"ok\"},"
        "{\"job_id\":\"job-1-3\",\"kind\":\"shell\",\"status\":\"running\","
        "\"resource\":\"/ws\",\"exit_code\":0,\"started_at\":2700,"
        "\"ended_at\":null,\"running_ms\":400}],"
        "\"history\":["
        "{\"job_id\":\"job-0-1\",\"kind\":\"shell\",\"status\":\"failed\","
        "\"resource\":\"\",\"exit_code\":124,\"started_at\":1000,"
        "\"ended_at\":1400,\"duration_ms\":400,\"background\":true,"
        "\"timed_out\":true,\"summary\":\"old output\","
        "\"cancel_source\":\"timeout\",\"output_bytes\":42}]}",
        fp);
  fclose(fp);
}

static void check_metrics_projection(cst_session_t *s, const char *sid,
                                     const char *metrics, const char *path) {
  char *js = cst_trajectory_json(s, sid, metrics);
  EXPECT(js != NULL, "projection with metrics");
  cJSON *root = js ? cJSON_Parse(js) : NULL;
  EXPECT(root != NULL, "projection is JSON");
  if (!root) {
    free(js);
    return;
  }
  EXPECT(num_eq(root, "version", 1), "version 1");
  const cJSON *sess = cJSON_GetObjectItemCaseSensitive(root, "session");
  EXPECT(cJSON_IsString(sess) && strcmp(sess->valuestring, sid) == 0,
         "session id");
  const cJSON *turns = cJSON_GetObjectItemCaseSensitive(root, "turns");
  const cJSON *reqs = cJSON_GetObjectItemCaseSensitive(root, "requests");
  EXPECT(cJSON_IsArray(turns) && cJSON_GetArraySize(turns) == 2,
         "2 turns projected");
  EXPECT(cJSON_IsArray(reqs) && cJSON_GetArraySize(reqs) == 3,
         "3 step requests projected");

  /* Background jobs from the runtime state file, with wall-clock spans. */
  const cJSON *jobs = cJSON_GetObjectItemCaseSensitive(root, "jobs");
  EXPECT(cJSON_IsArray(jobs) && cJSON_GetArraySize(jobs) == 3,
         "history + runtime jobs projected");
  const cJSON *job0 = cJSON_GetArrayItem(jobs, 0);
  const cJSON *job1 = cJSON_GetArrayItem(jobs, 1);
  const cJSON *job2 = cJSON_GetArrayItem(jobs, 2);
  const cJSON *j0id = job0 ? cJSON_GetObjectItemCaseSensitive(job0, "id") : NULL;
  EXPECT(cJSON_IsString(j0id) && strcmp(j0id->valuestring, "job-0-1") == 0,
         "historical job id projected first");
  const cJSON *j0sum =
      job0 ? cJSON_GetObjectItemCaseSensitive(job0, "summary") : NULL;
  const cJSON *j0can =
      job0 ? cJSON_GetObjectItemCaseSensitive(job0, "cancel_source") : NULL;
  const cJSON *j0bg =
      job0 ? cJSON_GetObjectItemCaseSensitive(job0, "background") : NULL;
  EXPECT(job0 && cJSON_IsString(j0sum) && strcmp(j0sum->valuestring, "old output") == 0,
         "historical summary projected");
  EXPECT(job0 && cJSON_IsString(j0can) && strcmp(j0can->valuestring, "timeout") == 0,
         "historical cancel source projected");
  EXPECT(cJSON_IsTrue(j0bg), "historical background flag projected");
  EXPECT(job0 && num_eq(job0, "output_bytes", 42), "historical output size projected");
  const cJSON *j1id = job1 ? cJSON_GetObjectItemCaseSensitive(job1, "id") : NULL;
  EXPECT(cJSON_IsString(j1id) && strcmp(j1id->valuestring, "job-1-2") == 0,
         "live job id");
  EXPECT(job1 && num_eq(job1, "started_at", 1500) &&
             num_eq(job1, "ended_at", 2600) &&
             num_eq(job1, "duration_ms", 1100),
         "completed job span");
  EXPECT(job2 && num_eq(job2, "started_at", 2700) &&
             num_eq(job2, "running_ms", 400),
         "running job start/elapsed");
  const cJSON *j2end =
      job2 ? cJSON_GetObjectItemCaseSensitive(job2, "ended_at") : NULL;
  EXPECT(cJSON_IsNull(j2end), "running job end is null");

  /* Message-level anchoring/grouping and attachments. */
  const cJSON *u1 = rec_by_id(turns, "msg:1");
  EXPECT(u1 != NULL, "user record msg:1");
  if (u1) {
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(u1, "kind");
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(u1, "text");
    const cJSON *a = cJSON_GetObjectItemCaseSensitive(u1, "attachments");
    EXPECT(cJSON_IsString(k) && strcmp(k->valuestring, "user") == 0,
           "user kind");
    EXPECT(cJSON_IsString(t) && strcmp(t->valuestring, "hello") == 0,
           "user text");
    EXPECT(cJSON_IsArray(a) && cJSON_GetArraySize(a) == 1, "user attachment");
    EXPECT(num_eq(u1, "turn", 1), "user turn");
  }

  const cJSON *think1 = rec_by_id(turns, "msg:2:reasoning");
  EXPECT(think1 != NULL, "reasoning record msg:2:reasoning");
  if (think1) {
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(think1, "kind");
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(think1, "text");
    EXPECT(cJSON_IsString(k) && strcmp(k->valuestring, "reasoning") == 0,
           "reasoning kind");
    EXPECT(cJSON_IsString(t) && strcmp(t->valuestring, "think A") == 0,
           "reasoning text persisted");
    EXPECT(num_eq(think1, "started_at", 1100), "reasoning started_at");
    EXPECT(num_eq(think1, "duration_ms", 800), "reasoning duration");
    EXPECT(num_eq(think1, "ttft_ms", 200), "reasoning ttft");
    EXPECT(num_eq(think1, "step", 0), "reasoning step");
    const cJSON *model = cJSON_GetObjectItemCaseSensitive(think1, "model");
    EXPECT(cJSON_IsString(model) &&
               strcmp(model->valuestring, "deepseek-chat") == 0,
           "request model");
    const cJSON *usage =
        cJSON_GetObjectItemCaseSensitive(think1, "usage");
    EXPECT(usage && num_eq(usage, "prompt", 100) &&
               num_eq(usage, "completion", 20) &&
               num_eq(usage, "cached", 40) &&
               num_eq(usage, "reasoning", 5),
           "usage attached");
  }
  const cJSON *asst1 = rec_by_id(turns, "msg:2");
  EXPECT(asst1 != NULL, "assistant record msg:2");
  if (asst1) {
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(asst1, "kind");
    EXPECT(cJSON_IsString(k) && strcmp(k->valuestring, "assistant") == 0,
           "assistant kind");
  }

  /* Tool call paired with its native result + call metrics timing. */
  const cJSON *c1 = rec_by_id(turns, "tool:c1");
  EXPECT(c1 != NULL, "paired tool record tool:c1");
  if (c1) {
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(c1, "name");
    const cJSON *result = cJSON_GetObjectItemCaseSensitive(c1, "result");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(c1, "args");
    EXPECT(cJSON_IsString(name) && strcmp(name->valuestring, "run_shell") == 0,
           "tool name");
    EXPECT(cJSON_IsString(result) && strstr(result->valuestring, "file1") &&
               !strstr(result->valuestring, "[tool "),
           "tool result body unframed");
    const cJSON *cmd =
        args ? cJSON_GetObjectItemCaseSensitive(args, "command") : NULL;
    EXPECT(cJSON_IsObject(args) && cJSON_IsString(cmd) &&
               strcmp(cmd->valuestring, "ls") == 0,
           "tool args parsed object");
    EXPECT(num_eq(c1, "exit", 0), "tool exit 0");
    EXPECT(num_eq(c1, "duration_ms", 300), "call duration from t_exec");
    EXPECT(num_eq(c1, "started_at", 1350), "call start relative to step");
    const cJSON *err = cJSON_GetObjectItemCaseSensitive(c1, "error");
    EXPECT(cJSON_IsFalse(err), "tool ok error=false");
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(c1, "status");
    EXPECT(cJSON_IsString(st) && strcmp(st->valuestring, "done") == 0,
           "tool status done");
  }
  const cJSON *c2 = rec_by_id(turns, "tool:c2");
  EXPECT(c2 != NULL, "pending tool record tool:c2 has stable id");
  if (c2) {
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(c2, "status");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(c2, "args");
    EXPECT(cJSON_IsString(st) && strcmp(st->valuestring, "pending") == 0,
           "tool without result stays pending");
    const cJSON *path = args ? cJSON_GetObjectItemCaseSensitive(args, "path")
                             : NULL;
    EXPECT(cJSON_IsString(path) && strcmp(path->valuestring, "a.c") == 0,
           "pending tool args parsed");
    EXPECT(num_eq(c2, "duration_ms", 50), "pending tool metrics duration");
  }

  /* Framed text-protocol result, non-zero exit -> error status. */
  const cJSON *c3 = rec_by_id(turns, "tool:c3");
  EXPECT(c3 != NULL, "paired tool record tool:c3");
  if (c3) {
    const cJSON *result = cJSON_GetObjectItemCaseSensitive(c3, "result");
    const cJSON *err = cJSON_GetObjectItemCaseSensitive(c3, "error");
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(c3, "status");
    EXPECT(cJSON_IsString(result) && strcmp(result->valuestring, "boom") == 0,
           "framed tool result body");
    EXPECT(num_eq(c3, "exit", 2), "tool exit 2");
    EXPECT(cJSON_IsTrue(err), "tool error true");
    EXPECT(cJSON_IsString(st) && strcmp(st->valuestring, "error") == 0,
           "tool status error");
    EXPECT(num_eq(c3, "duration_ms", 120), "tool error duration");
    EXPECT(num_eq(c3, "started_at", 2180), "tool error derived start");
  }

  const cJSON *note = rec_by_id(turns, "msg:6");
  EXPECT(note != NULL, "note record msg:6");
  if (note) {
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(note, "kind");
    EXPECT(cJSON_IsString(k) && strcmp(k->valuestring, "context") == 0,
           "note kind=context");
  }
  const cJSON *errnote = rec_by_id(turns, "msg:9");
  EXPECT(errnote != NULL, "error note record msg:9");
  if (errnote) {
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(errnote, "kind");
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(errnote, "status");
    EXPECT(cJSON_IsString(k) && strcmp(k->valuestring, "error") == 0,
           "error note kind");
    EXPECT(cJSON_IsString(st) && strcmp(st->valuestring, "error") == 0,
           "error note status");
  }

  /* Requests include failure, error message, and null ttft when unknown. */
  const cJSON *r10 = req_by_step(reqs, 1, 0);
  EXPECT(r10 != NULL, "request 1:0");
  if (r10) {
    EXPECT(num_eq(r10, "duration_ms", 800), "request 1:0 duration");
    EXPECT(num_eq(r10, "ttft_ms", 200), "request 1:0 ttft");
    const cJSON *u = cJSON_GetObjectItemCaseSensitive(r10, "usage");
    EXPECT(u && num_eq(u, "prompt", 100), "request 1:0 usage");
    const cJSON *ok = cJSON_GetObjectItemCaseSensitive(r10, "ok");
    EXPECT(cJSON_IsTrue(ok), "request 1:0 ok");
  }
  const cJSON *r11 = req_by_step(reqs, 1, 1);
  EXPECT(r11 != NULL, "request 1:1");
  if (r11) {
    const cJSON *ok = cJSON_GetObjectItemCaseSensitive(r11, "ok");
    const cJSON *er = cJSON_GetObjectItemCaseSensitive(r11, "error");
    const cJSON *fr = cJSON_GetObjectItemCaseSensitive(r11, "finish_reason");
    EXPECT(cJSON_IsFalse(ok), "request 1:1 ok=false");
    EXPECT(cJSON_IsString(er) && strcmp(er->valuestring, "boom") == 0,
           "request 1:1 error");
    EXPECT(cJSON_IsString(fr) && strcmp(fr->valuestring, "length") == 0,
           "request 1:1 finish_reason");
  }
  const cJSON *r20 = req_by_step(reqs, 2, 0);
  EXPECT(r20 != NULL, "request 2:0");
  if (r20) {
    const cJSON *ttft = cJSON_GetObjectItemCaseSensitive(r20, "ttft_ms");
    EXPECT(cJSON_IsNull(ttft), "missing ttft is JSON null, not invented");
    EXPECT(num_eq(r20, "duration_ms", 400), "request 2:0 duration");
  }

  /* Turn summaries from metrics. */
  const cJSON *t1 = cJSON_GetArrayItem(turns, 0);
  EXPECT(t1 && num_eq(t1, "started_at", 1000) &&
             num_eq(t1, "duration_ms", 1500) &&
             num_eq(t1, "ended_at", 2500),
         "turn 1 timing summary");
  const cJSON *t1ok = t1 ? cJSON_GetObjectItemCaseSensitive(t1, "ok") : NULL;
  EXPECT(cJSON_IsTrue(t1ok), "turn 1 ok");

  /* Stable IDs and same projection when read from disk. */
  char *js2 = cst_trajectory_json_path(path, sid, metrics);
  EXPECT(js2 != NULL, "projection from path");
  cJSON *root2 = js2 ? cJSON_Parse(js2) : NULL;
  const cJSON *turns2 = root2 ? cJSON_GetObjectItemCaseSensitive(root2, "turns") : NULL;
  EXPECT(rec_by_id(turns2, "tool:c1") != NULL,
         "stable tool id after reopen");
  EXPECT(rec_by_id(turns2, "msg:2:reasoning") != NULL,
         "stable message ids after reopen");
  const cJSON *jobs2 =
      root2 ? cJSON_GetObjectItemCaseSensitive(root2, "jobs") : NULL;
  EXPECT(cJSON_IsArray(jobs2) && cJSON_GetArraySize(jobs2) == 3,
         "history + jobs projected from path");
  cJSON_Delete(root2);
  free(js2);

  cJSON_Delete(root);
  free(js);
}

static void check_no_metrics(cst_session_t *s, const char *sid) {
  char *js = cst_trajectory_json(s, sid, NULL);
  EXPECT(js != NULL, "projection without metrics");
  cJSON *root = js ? cJSON_Parse(js) : NULL;
  EXPECT(root != NULL, "degraded projection is JSON");
  if (!root) {
    free(js);
    return;
  }
  const cJSON *turns = cJSON_GetObjectItemCaseSensitive(root, "turns");
  const cJSON *reqs = cJSON_GetObjectItemCaseSensitive(root, "requests");
  EXPECT(cJSON_IsArray(turns) && cJSON_GetArraySize(turns) == 2,
         "records still projected without metrics");
  EXPECT(cJSON_IsArray(reqs) && cJSON_GetArraySize(reqs) == 0,
         "no requests without metrics");
  const cJSON *think = rec_by_id(turns, "msg:2:reasoning");
  EXPECT(think != NULL, "reasoning still present without metrics");
  if (think) {
    const cJSON *dur = cJSON_GetObjectItemCaseSensitive(think, "duration_ms");
    const cJSON *sa = cJSON_GetObjectItemCaseSensitive(think, "started_at");
    const cJSON *ttft = cJSON_GetObjectItemCaseSensitive(think, "ttft_ms");
    const cJSON *usage = cJSON_GetObjectItemCaseSensitive(think, "usage");
    const cJSON *model = cJSON_GetObjectItemCaseSensitive(think, "model");
    EXPECT(cJSON_IsNull(dur), "duration null without metrics");
    EXPECT(cJSON_IsNull(sa), "started_at null without metrics");
    EXPECT(cJSON_IsNull(ttft), "ttft null without metrics");
    EXPECT(cJSON_IsNull(usage), "usage null without metrics");
    EXPECT(cJSON_IsNull(model), "model null without metrics");
  }
  const cJSON *c1 = rec_by_id(turns, "tool:c1");
  EXPECT(c1 != NULL, "tool still paired without metrics");
  if (c1) {
    const cJSON *result = cJSON_GetObjectItemCaseSensitive(c1, "result");
    const cJSON *dur = cJSON_GetObjectItemCaseSensitive(c1, "duration_ms");
    EXPECT(cJSON_IsString(result) && strstr(result->valuestring, "file1"),
           "tool result still present without metrics");
    EXPECT(cJSON_IsNull(dur), "tool duration null without metrics");
  }
  cJSON_Delete(root);
  free(js);
}

int main(void) {
  char tmp[900];
  if (os_temp_dir(tmp, sizeof(tmp)) != 0)
    snprintf(tmp, sizeof(tmp), ".");
  char path[1200], metrics[1200], missing[1200];
  snprintf(path, sizeof(path), "%s/cst-traj-test-%d.jsonl", tmp, os_getpid());
  snprintf(metrics, sizeof(metrics), "%s/cst-traj-test-%d.metrics.jsonl", tmp,
           os_getpid());
  snprintf(missing, sizeof(missing), "%s/cst-traj-test-%d-missing.jsonl", tmp,
           os_getpid());
  remove(path);
  remove(metrics);
  remove(missing);

  cst_session_t *s = cst_session_open(path);
  EXPECT(s != NULL, "open session");
  if (!s)
    return 1;

  cst_attachment_t att;
  memset(&att, 0, sizeof(att));
  snprintf(att.id, sizeof(att.id), "img-1");
  snprintf(att.name, sizeof(att.name), "shot.png");
  snprintf(att.mime, sizeof(att.mime), "image/png");
  snprintf(att.rel, sizeof(att.rel), "img.png");
  att.bytes = 123;
  att.width = 10;
  att.height = 20;

  append(s, CST_ROLE_SYSTEM, "sys", NULL, NULL, NULL, NULL, NULL, NULL);
  append(s, CST_ROLE_USER, "hello", NULL, NULL, NULL, NULL,
         "{\"turn\":1,\"step\":0,\"ts\":1000}", &att);
  append(s, CST_ROLE_ASSISTANT, "calling tool", "think A", NULL, NULL, CALLS1,
         "{\"turn\":1,\"step\":0,\"ts\":1200}", NULL);
  append(s, CST_ROLE_TOOL, "[tool run_shell id=c1 exit=0]\nfile1\nfile2\n",
         NULL, "c1", "run_shell", NULL,
         "{\"turn\":1,\"step\":0,\"ts\":1600}", NULL);
  append(s, CST_ROLE_ASSISTANT, "done", "think B", NULL, NULL, CALLS2,
         "{\"turn\":1,\"step\":1,\"ts\":2000}", NULL);
  append(s, CST_ROLE_USER, "result c3 exit=2 4\nboom\nend", NULL, "c3",
         "run_shell", NULL,
         "{\"kind\":\"tool_result\",\"turn\":1,\"step\":1,\"ts\":2300}", NULL);
  append(s, CST_ROLE_USER, "note text", NULL, NULL, NULL, NULL,
         "{\"kind\":\"task_controls\",\"turn\":1,\"step\":1,\"ts\":2400}",
         NULL);
  append(s, CST_ROLE_USER, "second", NULL, NULL, NULL, NULL,
         "{\"turn\":2,\"step\":0,\"ts\":3000}", NULL);
  append(s, CST_ROLE_ASSISTANT, "ok", NULL, NULL, NULL, NULL,
         "{\"turn\":2,\"step\":0,\"ts\":3500}", NULL);
  append(s, CST_ROLE_USER, "something failed", NULL, NULL, NULL, NULL,
         "{\"kind\":\"error\",\"turn\":2,\"step\":0,\"ts\":3600}", NULL);

  write_metrics(metrics);
  write_jobs(path);
  check_metrics_projection(s, "sess-traj", metrics, path);
  check_no_metrics(s, "sess-traj");

  /* Missing transcript never creates a file. */
  char *none = cst_trajectory_json_path(missing, "x", NULL);
  EXPECT(none == NULL, "missing transcript returns NULL");
  FILE *probe = fopen(missing, "rb");
  EXPECT(probe == NULL, "missing transcript not created");
  if (probe)
    fclose(probe);

  cst_session_close(s);
  remove(path);
  remove(metrics);
  {
    char jobs_path[1400];
    snprintf(jobs_path, sizeof(jobs_path), "%s.task-v2.json", path);
    remove(jobs_path);
  }

  if (nfail) {
    fprintf(stderr, "%d trajectory test(s) failed\n", nfail);
    return 1;
  }
  printf("test_trajectory: ok\n");
  return 0;
}
