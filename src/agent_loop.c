#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cJSON.h"
#include "cst_attach.h"
#include "cst_agent.h"
#include "cst_pkg.h"
#include "cst_modes.h"
#include "cst_models.h"
#include "cst_mcp.h"
#include "cst_metrics.h"
#include "cst_parliament.h"
#include "cst_perms.h"
#include "cst_plugins.h"
#include "cst_realm.h"
#include "cst_sandbox.h"
#include "cst_skills.h"
#include "cst_subagent.h"
#include "cst_runtime.h"
#include "cst_worktree.h"
#include "cst_tools.h"
#include "cst_undo.h"
#include "cst_util.h"
#include "mm_tool.h"
#include "os_compat.h"
#include "cst_hermit_glyph.h"

#include "agent_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <time.h>
#ifndef _WIN32
#include <sys/utsname.h>
#endif
#include <stdlib.h>
#include <string.h>


/* Request-only nudges (never persisted). This is the deferred CoT / nudge
 * slot: text is attached to the next API request by agent_build_request_msgs
 * and cleared afterward — never append_msg'd into the session.
 *
 * Priority when several could apply in one step:
 *   1) NUDGE_FINAL (last step after tools)
 *   2) completion_repair (persisted user note: fake complete / open todos)
 *   3) NUDGE_EMPTY (blank / reasoning-cap empty)
 *   4) NUDGE_IDLE  (non-empty text, no tool calls; G1 cot_slot)
 *   5) plugin next_cot (queued from a prior turn_end; only if 1–4 idle)
 */
static const char NUDGE_EMPTY[] =
    "[cst] Your previous reply was empty. If work remains on the task, make "
    "the next tool call now; otherwise give a short final answer in the user's "
    "language. Do not send a blank message.";
static const char NUDGE_IDLE[] =
    "[cst] Your previous reply ended without tool calls. If this task still "
    "requires file changes, commands, or verification that you can do with "
    "your tools, continue with those tool calls now rather than handing steps "
    "to the user. If you were answering a question, discussing an approach, "
    "or already done, finish normally in the user's language.";
static const char NUDGE_FINAL[] =
    "[cst] The step budget for this turn is exhausted. Do NOT call any tools. "
    "Answer now in plain text, in the user's language: summarize what was done, "
    "what evidence exists, and what remains.";

static int par_max_cap(void) {
  const char *e = hermit_getenv("PAR_MAX");
  int n = e && e[0] ? atoi(e) : PAR_MAX_DEFAULT;
  if (n < 1)
    n = 1;
  if (n > PAR_MAX_HARD)
    n = PAR_MAX_HARD;
  return n;
}


/* --- agent --------------------------------------------------------------- */

/* How long one turn sits on its running jobs before handing the decision back
 * to the model. A job whose child wedged on its own pipe, or a protected cancel
 * the resource owner never answers, otherwise blocks the turn — and with it the
 * whole UI — forever: nothing in the runtime is time-bounded by itself. */
#define JOB_WAIT_DEFAULT_MS 60000
#define JOB_WAIT_MIN_MS 200
#define JOB_WAIT_MAX_MS 600000
static int job_wait_budget_ms(void) {
  const char *e = hermit_getenv("JOB_WAIT_MS");
  int n = e && e[0] ? atoi(e) : JOB_WAIT_DEFAULT_MS;
  if (n < JOB_WAIT_MIN_MS)
    n = JOB_WAIT_MIN_MS;
  if (n > JOB_WAIT_MAX_MS)
    n = JOB_WAIT_MAX_MS;
  return n;
}

/* "job-3-7(run_shell,running), …" for the still-running current-revision jobs.
 * Returns how many were listed, or 0 when the state cannot be read. */
static int pending_job_list(cst_runtime_t *rt, char *dst, size_t dst_sz) {
  int shown = 0;
  dst[0] = 0;
  char *state = cst_runtime_json(rt);
  cJSON *json = state ? cJSON_Parse(state) : NULL;
  const cJSON *job;
  unsigned long rev = cst_runtime_revision(rt);
  cJSON_ArrayForEach(job, cJSON_GetObjectItemCaseSensitive(json, "jobs")) {
    const cJSON *revision = cJSON_GetObjectItemCaseSensitive(job, "revision");
    const cJSON *status = cJSON_GetObjectItemCaseSensitive(job, "status");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(job, "job_id");
    const cJSON *kind = cJSON_GetObjectItemCaseSensitive(job, "kind");
    if (!cJSON_IsNumber(revision) || (unsigned long)revision->valuedouble != rev ||
        !cJSON_IsString(status) ||
        (strcmp(status->valuestring, "queued") &&
         strncmp(status->valuestring, "running", 7)) ||
        !cJSON_IsString(id))
      continue;
    if (shown >= 8 || strlen(dst) + 96 > dst_sz)
      break;
    if (shown)
      strncat(dst, ", ", dst_sz - strlen(dst) - 1);
    const char *k = cJSON_IsString(kind) ? kind->valuestring : "job";
    snprintf(dst + strlen(dst), dst_sz - strlen(dst), "%s(%s,%s)", id->valuestring,
             k, status->valuestring);
    shown++;
  }
  cJSON_Delete(json);
  free(state);
  return shown;
}

static double rel_ms(const turn_t *t) { return os_now_ms() - t->t0; }

static void hook_status(const turn_t *t, const char *msg) {
  if (t->hooks && t->hooks->on_status)
    t->hooks->on_status(msg, t->hooks->userdata);
}

/* Provider pacing, surfaced the same way a step is: without this the UI just
 * goes quiet for a minute with no explanation. */
static void on_llm_wait(const char *reason, long wait_ms, void *ud) {
  turn_t *t = ud;
  char msg[160];
  if (reason && strcmp(reason, "429") == 0)
    snprintf(msg, sizeof(msg),
             "rate limited by the provider — waiting %.0fs before retrying",
             wait_ms / 1000.0);
  else if (reason && strcmp(reason, "adaptive") == 0)
    snprintf(msg, sizeof(msg),
             "pacing below the limit the provider taught us — waiting %.0fs",
             wait_ms / 1000.0);
  else
    snprintf(msg, sizeof(msg),
             "pacing below the per-minute token limit — waiting %.0fs",
             wait_ms / 1000.0);
  hook_status(t, msg);
}

static double ms2(double v) {
  return v < 0 ? v : (double)(long long)(v * 100.0 + 0.5) / 100.0;
}

static void hook_tool(const turn_t *t, const char *phase,
                      const ctl_tool_call_t *c, const char *detail) {
  if (t->hooks && t->hooks->on_tool_event)
    t->hooks->on_tool_event(phase, c, detail, t->hooks->userdata);
}

static int text_is_meaningful(const char *s, size_t n) {
  /* Count Unicode scalar values that are not ASCII whitespace / C0 controls.
   * A single CJK character or emoji is enough to count as a reply. */
  size_t visible = 0;
  for (size_t i = 0; i < n;) {
    unsigned char c = (unsigned char)s[i];
    if (c < 0x80) {
      if (c > 0x20)
        visible++;
      i++;
    } else {
      size_t need = c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
      if (i + need > n)
        break;
      visible++;
      i += need;
    }
    if (visible >= 1)
      return 1;
  }
  return 0;
}

/* True when todo_write left any non-[x] line (including [ ] / [~]). */
static int todo_has_open(const char *todo) {
  for (const char *p = todo; p && *p;) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    if (len > 0 && !(len >= 3 && p[0] == '[' &&
                     (p[1] == 'x' || p[1] == 'X') && p[2] == ']'))
      return 1;
    p = nl ? nl + 1 : p + len;
  }
  return 0;
}

/* Cap for NUDGE_IDLE retries this turn. HERMIT_/CST_IDLE_RETRIES; default 1,
 * clamp to [0, 2] (0 disables). */
static int idle_retry_cap(void) {
  const char *e = hermit_getenv("IDLE_RETRIES");
  int n = (e && e[0]) ? atoi(e) : 1;
  if (n < 0)
    n = 0;
  if (n > 2)
    n = 2;
  return n;
}

const char *agent_trim_left(const char *s) {
  while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t')
    s++;
  return s;
}

static void copy_call(ctl_tool_call_t *dst, const ctl_tool_call_t *src) {
  memset(dst, 0, sizeof(*dst));
  memcpy(dst->id, src->id, sizeof(dst->id));
  memcpy(dst->name, src->name, sizeof(dst->name));
  for (int i = 0; i < src->nargs; i++) {
    ctl_arg_t *d = &dst->args[dst->nargs];
    memcpy(d->key, src->args[i].key, sizeof(d->key));
    d->value_len = src->args[i].value_len;
    d->value = malloc(d->value_len + 1);
    if (!d->value)
      continue;
    if (d->value_len)
      memcpy(d->value, src->args[i].value, d->value_len);
    d->value[d->value_len] = 0;
    dst->nargs++;
  }
}

static pcall_t *push_call(turn_t *t) {
  if (t->ncalls == t->cap) {
    int nc = t->cap ? t->cap * 2 : 4;
    pcall_t *nv = realloc(t->calls, (size_t)nc * sizeof(pcall_t));
    if (!nv)
      return NULL;
    t->calls = nv;
    t->cap = nc;
  }
  pcall_t *pc = &t->calls[t->ncalls++];
  memset(pc, 0, sizeof(*pc));
  pc->t_exec_start = pc->t_exec_end = -1;
  return pc;
}

static void turn_free(turn_t *t) {
  for (int i = 0; i < t->ncalls; i++) {
    cst_tool_call_clear(&t->calls[i].call);
    free(t->calls[i].raw_args);
    free(t->calls[i].extra);
    free(t->calls[i].output);
    cst_attachments_free(t->calls[i].attach, t->calls[i].nattach);
  }
  free(t->calls);
  t->calls = NULL;
  t->ncalls = t->cap = 0;
  cst_buf_free(&t->text);
  cst_buf_free(&t->raw);
  cst_buf_free(&t->think);
  if (t->mm)
    mm_scan_destroy(t->mm);
  if (t->ctl)
    ctl_parser_destroy(t->ctl);
  t->mm = NULL;
  t->ctl = NULL;
}

static uint64_t call_hash(const ctl_tool_call_t *c) {
  uint64_t h = cst_fnv1a64(CST_FNV_INIT, c->name, strlen(c->name));
  for (int i = 0; i < c->nargs; i++) {
    h = cst_fnv1a64(h, "\x1f", 1);
    h = cst_fnv1a64(h, c->args[i].key, strlen(c->args[i].key));
    h = cst_fnv1a64(h, "=", 1);
    if (c->args[i].value)
      h = cst_fnv1a64(h, c->args[i].value, c->args[i].value_len);
  }
  return h;
}

static void args_detail(const ctl_tool_call_t *c, char *out, size_t n) {
  size_t used = 0;
  out[0] = 0;
  for (int i = 0; i < c->nargs && used + 8 < n; i++) {
    const char *v = c->args[i].value ? c->args[i].value : "";
    int k = snprintf(out + used, n - used, "%s%s=%.*s", i ? " " : "",
                     c->args[i].key, (int)(c->args[i].value_len > 160
                                               ? 160
                                               : c->args[i].value_len),
                     v);
    if (k < 0)
      break;
    used += (size_t)k;
    if (used >= n)
      used = n - 1;
  }
}

static void set_output(pcall_t *pc, const char *s, size_t n, int code) {
  free(pc->output);
  size_t keep = n;
  int trunc = 0;
  if (keep > TOOL_OUT_CAP) {
    keep = cst_utf8_floor(s, TOOL_OUT_CAP);
    trunc = 1;
  }
  cst_buf_t b = {0};
  cst_buf_append(&b, s ? s : "", keep);
  if (trunc)
    cst_buf_printf(&b, "\n[truncated bytes=%zu]", n);
  pc->output_len = b.len;
  pc->output = cst_buf_steal(&b);
  pc->exit_code = code;
}

static void append_output(pcall_t *pc, const char *note) {
  cst_buf_t b = {0};
  cst_buf_append(&b, pc->output ? pc->output : "", pc->output_len);
  cst_buf_puts(&b, note);
  free(pc->output);
  pc->output_len = b.len;
  pc->output = cst_buf_steal(&b);
}

static void emit_call_metrics(turn_t *t, const pcall_t *pc) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "type", "call");
  cJSON_AddNumberToObject(o, "turn", t->a->turn_no);
  cJSON_AddNumberToObject(o, "step", t->step);
  cJSON_AddStringToObject(o, "protocol", cst_protocol_name(t->proto));
  cJSON_AddStringToObject(o, "origin", pc->origin ? pc->origin : "");
  cJSON_AddStringToObject(o, "id", pc->call.id);
  cJSON_AddStringToObject(o, "name", pc->call.name);
  cJSON_AddNumberToObject(o, "t_call_open", ms2(pc->t_open));
  cJSON_AddNumberToObject(o, "t_call_ready", ms2(pc->t_ready));
  cJSON_AddNumberToObject(o, "t_exec_start", ms2(pc->t_exec_start));
  cJSON_AddNumberToObject(o, "t_exec_end", ms2(pc->t_exec_end));
  cJSON_AddNumberToObject(o, "exit", pc->exit_code);
  cJSON_AddNumberToObject(o, "bytes_out", (double)pc->output_len);
  if (pc->t_exec_start >= 0 && pc->t_exec_end >= pc->t_exec_start)
    cJSON_AddNumberToObject(o, "duration_ms",
                            ms2(pc->t_exec_end - pc->t_exec_start));
  static const char *const st[] = {"ok", "denied", "dup", "unknown",
                                   "invalid_args"};
  cJSON_AddStringToObject(o, "status", st[pc->status]);
  cst_metrics_emit(t->a->metrics, o);
}

static void undo_snapshot(cst_agent_t *a, const ctl_tool_call_t *c,
                          int *partial) {
  /* rename_symbol snapshots every file it rewrites (its `path` is a scope,
   * not a file); snapshotting a directory would make /undo try to delete it. */
  if (!strcmp(c->name, "rename_symbol"))
    return;
  char paths[CST_TOOL_MAX_TARGETS][1024];
  int complete = 1;
  int n = cst_tool_targets_ex(c, paths, CST_TOOL_MAX_TARGETS, &complete);
  /* A path we cannot record is a change we cannot undo: say so on the result
   * rather than letting /undo restore a silent subset. */
  if (!complete)
    *partial = 1;
  if (n <= 0)
    return;
  char sid[256];
  if (a->cfg.undo_sid[0])
    snprintf(sid, sizeof(sid), "%s", a->cfg.undo_sid);
  else
    cst_agent_session_id(a, sid, sizeof(sid));
  for (int i = 0; i < n; i++)
    cst_undo_snapshot(a->cfg.workspace_root, sid, a->undo_tag, paths[i]);
}

void cst_agent_undo_key(const cst_agent_t *a, char *sid, size_t sid_sz,
                        char *tag, size_t tag_sz) {
  if (a->cfg.undo_sid[0])
    snprintf(sid, sid_sz, "%s", a->cfg.undo_sid);
  else
    cst_agent_session_id(a, sid, sid_sz);
  snprintf(tag, tag_sz, "%s", a->undo_tag);
}

static void agent_set_todo(const char *text, void *ud) {
  turn_t *t = ud;
  free(t->a->todo);
  t->a->todo = text ? strdup(text) : NULL;
  if (t->hooks && t->hooks->on_todo)
    t->hooks->on_todo(text, t->hooks->userdata);
}

static int agent_ask(const char *q, const char *opts, char *ans, size_t n,
                     void *ud) {
  turn_t *t = ud;
  return t->hooks->on_ask_user(q, opts, ans, n, t->hooks->userdata);
}

static const char *tool_cmd(const ctl_tool_call_t *c) {
  for (int i = 0; i < c->nargs; i++) {
    if (strcmp(c->args[i].key, "cmd") == 0 ||
        strcmp(c->args[i].key, "command") == 0)
      return c->args[i].value ? c->args[i].value : "";
  }
  return NULL;
}

static const char *tool_arg(const ctl_tool_call_t *c, const char *key) {
  if (!c || !key)
    return NULL;
  for (int i = 0; i < c->nargs; i++)
    if (strcmp(c->args[i].key, key) == 0)
      return c->args[i].value ? c->args[i].value : "";
  return NULL;
}

/* Single source of truth for whether a concrete call has side effects:
 * download writes a file, worker_start kind!=read mutates, and run_shell is
 * non-mutating only when read_only_shell is set and the command is safe. */
static int call_mutating(const cst_agent_config_t *cfg,
                         const cst_tool_def_t *def, const ctl_tool_call_t *c) {
  if (!def)
    return 0;
  if (def->perm == CST_TP_SHELL) {
    const char *cmd = (cfg && cfg->read_only_shell && c &&
                       !strcmp(c->name, "run_shell"))
                          ? tool_cmd(c)
                          : NULL;
    return (cmd && cst_shell_is_safe(cmd)) ? 0 : 1;
  }
  if (def->perm == CST_TP_WRITE || !strcmp(def->name, "download"))
    return 1;
  if (!strcmp(def->name, "task"))
    return (def->parallel && def->parallel(c, def->ud)) ? 0 : 1;
  if (!strcmp(def->name, "worker_start")) {
    const char *kind = tool_arg(c, "kind");
    return (kind && !strcmp(kind, "read")) ? 0 : 1;
  }
  return 0;
}

static int plan_mode_refused(const cst_agent_config_t *cfg,
                             const cst_tool_def_t *def,
                             const ctl_tool_call_t *c) {
  if (!cfg || !cfg->plan_mode || !def)
    return 0;
  if (cfg->read_only_shell && def->perm == CST_TP_SHELL && c &&
      !strcmp(c->name, "run_shell") && tool_cmd(c) &&
      cst_shell_is_safe(tool_cmd(c)))
    return 0;
  return def->perm == CST_TP_WRITE || def->perm == CST_TP_SHELL ||
         call_mutating(cfg, def, c);
}

static void deny_plan_mode(turn_t *t, pcall_t *pc, const char *detail) {
  char msg[320];
  snprintf(msg, sizeof(msg),
           "error: Plan mode is on (read-only), so %.64s was not run. Keep "
           "investigating with read-only tools and answer with a plan; the "
           "user switches to Build mode to carry it out.",
           pc->call.name);
  set_output(pc, msg, strlen(msg), 1);
  pc->status = PC_DENIED;
  hook_tool(t, "denied", &pc->call, detail);
}

static int needs_confirm(const cst_agent_config_t *cfg, cst_tool_perm_t p) {
  switch (p) {
  case CST_TP_SHELL:
    return cfg->confirm_shell;
  case CST_TP_WRITE:
    return cfg->confirm_write;
  case CST_TP_NET:
    return cfg->confirm_net;
  default:
    return 0;
  }
}

/* A sandboxed run_shell looked blocked: ask whether to rerun it outside the
 * sandbox. On yes, *tr is replaced by the unsandboxed result; on no, a note
 * tells the model why it failed. */
static void sandbox_escalate(turn_t *t, cst_tool_ctx_t *ctx,
                             const ctl_tool_call_t *c, const char *cmd,
                             cst_tool_result_t *tr) {
  cst_agent_t *a = t->a;
  int ans = CST_PERM_DENY;
  if (t->hooks && t->hooks->on_permission && !a->cancel) {
    size_t tail = tr->out_len > 1500 ? 1500 : tr->out_len;
    cst_buf_t d = {0};
    cst_buf_puts(&d, CST_PERM_SANDBOX);
    if (tr->out)
      cst_buf_append(&d, tr->out + tr->out_len - tail, tail);
    char *detail = cst_buf_steal(&d);
    hook_status(t, "blocked by the sandbox");
    ans = t->hooks->on_permission(c->name, detail ? detail : CST_PERM_SANDBOX,
                                  cmd, t->hooks->userdata);
    free(detail);
  }
  if (ans == CST_PERM_DENY) {
    const char *note =
        (t->hooks && t->hooks->on_permission)
            ? "\n[cst: blocked by the sandbox (writes are limited to the "
              "workspace and temp dir); the user did not allow running it "
              "outside]\n"
            : "\n[cst: blocked by the sandbox (writes are limited to the "
              "workspace and temp dir); no interactive approval channel to "
              "rerun outside — use CST_APPROVAL=yolo or the TUI]\n";
    cst_buf_t b = {0};
    if (tr->out)
      cst_buf_append(&b, tr->out, tr->out_len);
    cst_buf_puts(&b, note);
    free(tr->out);
    tr->out_len = b.len;
    tr->out = cst_buf_steal(&b);
    return;
  }
  if (ans == CST_PERM_ALWAYS_PREFIX) {
    char pre[128];
    cst_perms_suggest_prefix(cmd, pre, sizeof(pre));
    if (pre[0])
      cst_perms_allow_prefix(a->perms, pre);
  } else if (ans == CST_PERM_ALWAYS_TOOL) {
    cst_perms_allow_tool(a->perms, c->name);
  }
  hook_status(t, "rerunning outside the sandbox");
  if (a->cancel || !cst_runtime_check(a->cfg.runtime, t->revision, 1, 0)) {
    const char *note =
        "\n[cst: the user allowed rerunning outside the sandbox, but the "
        "task was cancelled or its instructions changed before the "
        "rerun; sandbox output above is unchanged]\n";
    cst_buf_t b = {0};
    if (tr->out)
      cst_buf_append(&b, tr->out, tr->out_len);
    cst_buf_puts(&b, note);
    free(tr->out);
    tr->out_len = b.len;
    tr->out = cst_buf_steal(&b);
    return;
  }
  cst_tool_result_free(tr);
  memset(tr, 0, sizeof(*tr));
  ctx->sandbox = 0;
  cst_tool_run(ctx, c, tr);
  cst_buf_t b = {0};
  cst_buf_puts(&b, "[cst: the sandbox blocked this command; the user allowed "
                   "rerunning it outside the sandbox. Output of that rerun:]\n");
  if (tr->out)
    cst_buf_append(&b, tr->out, tr->out_len);
  free(tr->out);
  tr->out_len = b.len;
  tr->out = cst_buf_steal(&b);
}

/* One call through approval, execution and bookkeeping. exec_begin and
 * exec_end run on the agent thread (they call hooks); exec_run may run on a
 * worker thread for read-only batches. */
typedef struct {
  cst_tool_ctx_t ctx;
  const cst_tool_def_t *def;
  const char *cmd;
  uint64_t h;
  unsigned long revision;
  int run;
  int executed; /* cst_tool_run was actually entered */
  int mutating;
  int undo_partial; /* some target could not be recorded for /undo */
  cst_tool_result_t tr;
} exec_t;

/* before_tool: a plugin may refuse the call or replace its arguments. The
 * rewritten call replaces pc->call in place, so validation, approval and the
 * executed command all see what the hook approved. */
static int plugin_before_tool(turn_t *t, pcall_t *pc) {
  if (!cst_pkg_hooks_armed(CST_PLUGIN_HOOK_BEFORE_TOOL))
    return 0;
  const cst_tool_def_t *def = cst_tool_find(pc->call.name);
  char *args = cst_tool_args_json(def, &pc->call);
  cst_plugin_hook_in_t in;
  memset(&in, 0, sizeof(in));
  in.workspace = t->a->cfg.workspace_root;
  in.tool = pc->call.name;
  in.args = args;
  cst_plugin_hook_out_t out;
  int ran = cst_pkg_hooks_run(CST_PLUGIN_HOOK_BEFORE_TOOL, &in, &out);
  free(args);
  if (ran <= 0) {
    cst_plugin_hook_out_free(&out);
    return 0;
  }
  if (out.deny) {
    char msg[512];
    snprintf(msg, sizeof(msg), "error: a plugin denied this call%.200s%s",
             out.reason ? ": " : "", out.reason ? out.reason : "");
    set_output(pc, msg, strlen(msg), 1);
    pc->status = PC_DENIED;
    hook_tool(t, "denied", &pc->call, "denied by a plugin hook");
    cst_plugin_hook_out_free(&out);
    return 1;
  }
  if (out.args && strcmp(out.args, "") != 0) {
    ctl_tool_call_t nc;
    if (cst_tool_call_from_native(&nc, pc->call.id, pc->call.name,
                                  out.args) == 0) {
      cst_tool_call_clear(&pc->call);
      pc->call = nc;
      /* the streamed arguments no longer describe the call that runs */
      free(pc->raw_args);
      pc->raw_args = strdup(out.args);
      hook_tool(t, "rewrite", &pc->call, "arguments rewritten by a plugin");
    }
  }
  cst_plugin_hook_out_free(&out);
  return 0;
}

/* after_tool: a plugin may replace the result the model reads. */
static void plugin_after_tool(turn_t *t, pcall_t *pc) {
  if (!cst_pkg_hooks_armed(CST_PLUGIN_HOOK_AFTER_TOOL))
    return;
  cst_plugin_hook_in_t in;
  memset(&in, 0, sizeof(in));
  in.workspace = t->a->cfg.workspace_root;
  in.tool = pc->call.name;
  in.output = pc->output ? pc->output : "";
  in.exit_code = pc->exit_code;
  cst_plugin_hook_out_t out;
  cst_pkg_hooks_run(CST_PLUGIN_HOOK_AFTER_TOOL, &in, &out);
  if (out.output && pc->status != PC_DENIED) {
    size_t n = strlen(out.output);
    set_output(pc, out.output, n, pc->exit_code);
  }
  cst_plugin_hook_out_free(&out);
}

static int fail_count(cst_agent_t *a, uint64_t h, int bump) {
  for (int i = 0; i < a->nfails; i++) {
    if (a->fails[i].hash == h)
      return bump ? ++a->fails[i].count : a->fails[i].count;
  }
  if (!bump)
    return 0;
  int slot = a->nfails < FAIL_FP_MAX ? a->nfails++ : (int)(h % FAIL_FP_MAX);
  a->fails[slot].hash = h;
  a->fails[slot].count = 1;
  return 1;
}

static void exec_begin(turn_t *t, pcall_t *pc, exec_t *x) {
  memset(x, 0, sizeof(*x));
  x->revision = t->revision;
  pc->done = 1;
  cst_agent_t *a = t->a;
  ctl_tool_call_t *c = &pc->call;
  pc->t_exec_start = rel_ms(t);
  char detail[512];
  args_detail(c, detail, sizeof(detail));
  const cst_tool_def_t *def = cst_tool_find(c->name);
  x->def = def;
  x->mutating = call_mutating(&a->cfg, def, c);
  if (!a->cfg.depth && x->mutating) {
    /* Name the owners: a refusal that only says "busy" leaves no way out, and
     * a stuck job then blocks every later write for the rest of the session. */
    char owners[512], message[1024];
    /* Only an explicit resource=workspace job holds the workspace exclusively;
     * ordinary background jobs never block file tools or later commands. */
    if (cst_runtime_workspace_exclusive_owners(a->cfg.runtime, owners,
                                               sizeof(owners))) {
      snprintf(message, sizeof(message),
               "error: a job holds the workspace exclusively (resource=workspace): %s. "
               "Inspect it with job_read (with ms), or release it with job_cancel; "
               "a job that ignores the first cancel accepts a second, which is "
               "how a hung one is freed. Then retry.",
               owners);
      set_output(pc, message, strlen(message), 1); pc->status = PC_DENIED; return;
    }
  }
  if (!cst_runtime_check(a->cfg.runtime, t->revision, x->mutating,
                         !strcmp(c->name, "task") || !strcmp(c->name, "worker_start"))) {
    const char *message = "error: task instructions changed, paused, or disallow this action; read task_state and follow the latest user instruction";
    set_output(pc, message, strlen(message), 1); pc->status = PC_DENIED; return;
  }

  cst_tool_ctx_t *ctx = &x->ctx;
  ctx->workspace_root = a->cfg.workspace_root;
  ctx->compact = a->cfg.tool_profile != CST_TOOLS_MINIMAL;
  ctx->set_todo = agent_set_todo;
  ctx->todo_ud = t;
  ctx->agent = a;
  ctx->cancel_flag = &a->cancel;
  ctx->hooks = t->hooks;
  if (a->cfg.worker_scope[0] && def && def->perm == CST_TP_WRITE) {
    char targets[CST_TOOL_MAX_TARGETS][1024];
    int count = cst_tool_targets(c, targets, CST_TOOL_MAX_TARGETS);
    for (int i = 0; i < count; i++) if (!cst_worktree_path_allowed(a->cfg.worker_scope, targets[i])) {
      const char *message = "error: file is outside this worker's declared scope";
      set_output(pc, message, strlen(message), 1); pc->status = PC_DENIED; return;
    }
  }
  if (t->hooks && t->hooks->on_ask_user) {
    ctx->ask = agent_ask;
    ctx->ask_ud = t;
  }

  if (a->cancel) {
    const char *msg = "error: cancelled by the user before it ran";
    set_output(pc, msg, strlen(msg), 130);
    pc->status = PC_DENIED;
    return;
  }
  if (!def || !cst_tool_active(&a->cfg, def)) {
    char *names = cst_tools_names(&a->cfg);
    char msg[768];
    snprintf(msg, sizeof(msg), "error: unknown tool \"%.64s\" (allowed: %s)",
             c->name, names ? names : "");
    free(names);
    set_output(pc, msg, strlen(msg), 1);
    pc->status = PC_UNKNOWN;
    hook_status(t, "unknown tool");
    return;
  }
  /* Plan mode keeps these in tools[] (a stable prefix) and refuses here. */
  if (plan_mode_refused(&a->cfg, def, c)) {
    deny_plan_mode(t, pc, detail);
    return;
  }
  if (pc->invalid) {
    const char *msg = "error: tool arguments are not a valid JSON object (or "
                      "exceed 1 MiB); nothing was executed";
    set_output(pc, msg, strlen(msg), 1);
    pc->status = PC_INVALID;
    return;
  }
  /* A plugin may rewrite the call or deny it; everything below (approval,
   * monitoring, execution) must see the rewritten call. */
  if (plugin_before_tool(t, pc)) {
    x->def = cst_tool_find(pc->call.name);
    return;
  }
  c = &pc->call;
  def = cst_tool_find(c->name);
  x->def = def;
  args_detail(c, detail, sizeof(detail));
  /* Plugin argument rewrites must re-pass every argument-dependent gate. */
  if (!def || !cst_tool_active(&a->cfg, def)) {
    char *names = cst_tools_names(&a->cfg);
    char msg[768];
    snprintf(msg, sizeof(msg), "error: unknown tool \"%.64s\" (allowed: %s)",
             c->name, names ? names : "");
    free(names);
    set_output(pc, msg, strlen(msg), 1);
    pc->status = PC_UNKNOWN;
    return;
  }
  if (a->cfg.worker_scope[0] && def->perm == CST_TP_WRITE) {
    char targets[CST_TOOL_MAX_TARGETS][1024];
    int count = cst_tool_targets(c, targets, CST_TOOL_MAX_TARGETS);
    for (int i = 0; i < count; i++) if (!cst_worktree_path_allowed(a->cfg.worker_scope, targets[i])) {
      const char *message = "error: file is outside this worker's declared scope";
      set_output(pc, message, strlen(message), 1); pc->status = PC_DENIED; return;
    }
  }
  if (plan_mode_refused(&a->cfg, def, c)) {
    deny_plan_mode(t, pc, detail);
    return;
  }
  /* Scoped worktree workers may only run shell inside an OS sandbox and can
   * never escalate out of it (otherwise they could write ../../../ in ws). */
  if (a->cfg.worker_scope[0] && def && def->perm == CST_TP_SHELL) {
    if (cst_sandbox_probe() == CST_SANDBOX_NONE) {
      const char *m = "error: scoped worker run_shell requires an OS sandbox (unavailable or disabled by SANDBOX=off). Use scope-allowed file tools or ask the parent agent to run verification commands.";
      set_output(pc, m, strlen(m), 1); pc->status = PC_DENIED; return;
    }
    ctx->sandbox = 1;
  }
  x->mutating = call_mutating(&a->cfg, def, c);
  uint64_t h = call_hash(c);
  x->h = h;
  if (fail_count(a, h, 0) >= 3) {
    const char *msg =
        "error: this exact call already failed 3+ times this turn; skipped. "
        "Change approach instead of repeating the same call.";
    set_output(pc, msg, strlen(msg), 1);
    pc->status = PC_DENIED;
    hook_status(t, "skip repeated failure");
    return;
  }
  int dup = 0;
  /* plugin and MCP results can change between identical calls */
  int external = def->owner && strncmp(def->owner, "builtin:", 8) != 0;
  if (def->perm == CST_TP_READ && !external) {
    for (int i = 0; i < a->nreads; i++) {
      if (a->reads[i].hash == h && a->reads[i].epoch == a->write_epoch) {
        dup = 1;
        break;
      }
    }
  } else if (def->perm == CST_TP_WRITE && ctx->compact) {
    /* the same write already applied and nothing changed since */
    for (int i = 0; i < a->nwrites; i++) {
      if (a->writes[i].hash == h && a->writes[i].epoch == a->write_epoch) {
        dup = 2;
        break;
      }
    }
  }
  int allow = 1, ask = 0;
  const char *cmd = def->perm == CST_TP_SHELL ? tool_cmd(c) : NULL;
  x->cmd = cmd;
  /* read_only_shell is a hard whitelist, never an approval prompt: neither
   * YOLO, perms allowlists nor an interactive user may widen it. */
  if (a->cfg.read_only_shell && def->perm == CST_TP_SHELL) {
    if (!cmd || !cst_shell_is_safe(cmd) ||
        strcmp(c->name, "run_shell") != 0) {
      const char *msg =
          "error: read-only shell mode only allows whitelisted read-only "
          "commands (git status/diff/log/show/branch listing, grep/rg, find "
          "without -exec/-delete, ls/cat/head/tail/wc/pwd/which/file/stat/du/"
          "tree/echo with pipes and >/dev/null or 2>&1). Build/test runners, "
          "write redirects and other commands are refused; give the exact "
          "command for the parent agent to run instead.";
      set_output(pc, msg, strlen(msg), 1);
      pc->status = PC_DENIED;
      hook_tool(t, "denied", c, detail);
      return;
    }
    if (cst_sandbox_probe() != CST_SANDBOX_NONE)
      ctx->sandbox = 1;
  }
  if (!dup && !def->auto_approve &&
      !(a->cfg.read_only_shell && cmd && cst_shell_is_safe(cmd)) &&
      needs_confirm(&a->cfg, def->perm) && !a->cfg.auto_approve &&
      !cst_perms_tool_allowed(a->perms, c->name) &&
      !(cmd && cst_perms_shell_allowed(a->perms, cmd))) {
    ask = 1;
    if (a->cfg.approval == CST_APPROVAL_AUTO) {
      if (def->perm == CST_TP_WRITE) {
        ask = 0;
      } else if (def->perm == CST_TP_SHELL) {
        if (cst_sandbox_probe() != CST_SANDBOX_NONE) {
          ctx->sandbox = 1;
          ask = 0;
        } else if (cmd && cst_shell_is_safe(cmd)) {
          ask = 0;
        }
      }
    }
  }
  if (ask) {
    if (t->hooks && t->hooks->on_permission) {
      char *preview = NULL;
      if (def->preview)
        cst_tool_preview(ctx, c, &preview);
      else if (cmd)
        preview = strdup(cmd);
      int ans = t->hooks->on_permission(c->name, detail[0] ? detail : c->name,
                                        preview, t->hooks->userdata);
      free(preview);
      allow = ans != CST_PERM_DENY;
      if (ans == CST_PERM_ALWAYS_TOOL) {
        cst_perms_allow_tool(a->perms, c->name);
      } else if (ans == CST_PERM_ALWAYS_PREFIX && cmd) {
        char pre[128];
        cst_perms_suggest_prefix(cmd, pre, sizeof(pre));
        if (pre[0])
          cst_perms_allow_prefix(a->perms, pre);
      }
    } else {
      allow = 0;
    }
  }
  if (dup == 2) {
    const char *msg = "note: this exact edit was already applied earlier in "
                      "this turn and nothing changed since; it was not run "
                      "again. Re-read the file if unsure of its state.";
    set_output(pc, msg, strlen(msg), 0);
    pc->status = PC_DUP;
    hook_status(t, "skip repeated edit");
  } else if (dup) {
    const char *msg =
        strcmp(c->name, "read_file") == 0
            ? "note: this exact read_file already ran earlier in this turn "
              "and no file changed since; reuse that output."
            : "note: this exact call already ran earlier in this turn and "
              "no file changed since; reuse that output.";
    set_output(pc, msg, strlen(msg), 0);
    pc->status = PC_DUP;
    hook_status(t, "skip duplicate read");
  } else if (!allow) {
    const char *msg =
        (t->hooks && t->hooks->on_permission)
            ? "denied by user"
            : "error: tool needs approval but no interactive channel is "
              "available (headless/auto without YOLO). Set CST_APPROVAL=yolo "
              "or CST_AUTO_APPROVE=1, or run in the TUI.";
    set_output(pc, msg, strlen(msg), 1);
    pc->status = PC_DENIED;
    hook_tool(t, "denied", c, detail);
  } else {
    if (a->cancel || !cst_runtime_check(a->cfg.runtime, t->revision, x->mutating,
          !strcmp(c->name, "task") || !strcmp(c->name, "worker_start"))) {
      const char *message = "error: task controls changed during approval; action was not executed";
      set_output(pc, message, strlen(message), 130); pc->status = PC_DENIED; return;
    }
    hook_tool(t, "run", c, NULL);
    if (def->perm == CST_TP_WRITE)
      undo_snapshot(a, c, &x->undo_partial);
    x->run = 1;
  }
}

static void exec_run(exec_t *x, const ctl_tool_call_t *c) {
  const cst_agent_config_t *cfg = cst_agent_config(x->ctx.agent);
  if (!cst_runtime_check(cfg->runtime, x->revision, x->mutating,
      !strcmp(c->name, "task") || !strcmp(c->name, "worker_start"))) {
    x->tr.out = strdup("error: stale task action rejected before execution");
    x->tr.out_len = strlen(x->tr.out); x->tr.exit_code = 130; return;
  }
  x->executed = 1;
  int rc = cst_tool_run(&x->ctx, c, &x->tr);
  if (rc != 0) {
    if (x->tr.exit_code == 0)
      x->tr.exit_code = 1;
    if (!x->tr.out || !x->tr.out[0]) {
      free(x->tr.out);
      x->tr.out = strdup(x->tr.exit_code == 130
                             ? "error: tool execution cancelled"
                             : "error: tool failed to execute");
      x->tr.out_len = x->tr.out ? strlen(x->tr.out) : 0;
    }
  } else if (!x->tr.out) {
    x->tr.out = strdup("");
    x->tr.out_len = 0;
  }
}

static void exec_end(turn_t *t, pcall_t *pc, exec_t *x) {
  cst_agent_t *a = t->a;
  ctl_tool_call_t *c = &pc->call;
  char *ev_ref = NULL;
  size_t raw_out_len = 0;
  char tail_copy[2049] = {0};
  size_t tail_len = 0;
  if (x->run) {
    if (!a->cfg.worker_scope[0] && !a->cfg.read_only_shell && x->ctx.sandbox &&
        x->cmd && cst_sandbox_blocked(x->tr.out, x->tr.out_len, x->tr.exit_code))
      sandbox_escalate(t, &x->ctx, c, x->cmd, &x->tr);
    cst_tool_result_t *tr = &x->tr;
    if (x->ctx.compact) {
      if (tr->exit_code != 0 && fail_count(a, x->h, 1) >= 2) {
        cst_buf_t b = {0};
        cst_buf_append(&b, tr->out ? tr->out : "", tr->out_len);
        cst_buf_printf(&b, "\n[cst: this exact call has now failed %d times "
                           "in this turn. Do not repeat it: read the error, "
                           "inspect the code, and change approach.]",
                       fail_count(a, x->h, 0));
        free(tr->out);
        tr->out_len = b.len;
        tr->out = cst_buf_steal(&b);
      }
    }
    set_output(pc, tr->out ? tr->out : "", tr->out_len, tr->exit_code);
    if (x->undo_partial) {
      cst_buf_t b = {0};
      cst_buf_append(&b, pc->output, pc->output_len);
      cst_buf_puts(&b, "\n[cst: this change could not be recorded for /undo — "
                      "a path was too long to store, or the call touched more "
                      "than 16 paths. /undo can restore only part of it; use "
                      "git to check or revert.]");
      set_output(pc, b.buf, b.len, pc->exit_code);
      cst_buf_free(&b);
    }
    /* after_tool sees the final result text (including the notes above) and
     * may replace it; the images and the fingerprints stay the tool's. */
    plugin_after_tool(t, pc);
    if (tr->attach && tr->nattach > 0) {
      cst_attachments_free(pc->attach, pc->nattach);
      pc->attach = cst_attachments_dup(tr->attach, tr->nattach);
      pc->nattach = pc->attach ? tr->nattach : 0;
    }
    if (x->executed && a->cfg.runtime &&
        strcmp(c->name, "task_state") && strcmp(c->name, "task_finish") &&
        strcmp(c->name, "job_read") && strcmp(c->name, "job_wait") &&
        strcmp(c->name, "evidence_read") && strcmp(c->name, "skill")) {
      /* Persist the FULL untruncated tool output (before the 48 KiB inline
       * cap), and remember the real tail (errors sit at the end of logs). */
      size_t raw_n = tr->out ? (tr->out_len ? tr->out_len : strlen(tr->out)) : 0;
      ev_ref = cst_runtime_evidence(a->cfg.runtime, c->name, tr->exit_code,
                                    tr->out ? tr->out : "", raw_n,
                                    x->mutating);
      raw_out_len = raw_n;
      if (tr->out && raw_n > 0) {
        size_t tstart = raw_n > 2048 ? raw_n - 2048 : 0;
        while (tstart < raw_n &&
               ((unsigned char)tr->out[tstart] & 0xc0) == 0x80)
          tstart++;
        tail_len = raw_n - tstart;
        memcpy(tail_copy, tr->out + tstart, tail_len);
        tail_copy[tail_len] = 0;
      }
    }
    cst_tool_result_free(tr);
    a->executed_any = 1;
    if (x->mutating)
      a->write_epoch++;
    if (x->def->perm == CST_TP_WRITE && pc->exit_code == 0) {
      int slot = a->nwrites < FAIL_FP_MAX ? a->nwrites++
                                          : (int)(x->h % FAIL_FP_MAX);
      a->writes[slot].hash = x->h;
      a->writes[slot].epoch = a->write_epoch;
    } else if (pc->exit_code == 0 && x->def->perm == CST_TP_READ) {
      int slot = a->nreads < READ_FP_MAX ? a->nreads++ : (int)(x->h % READ_FP_MAX);
      a->reads[slot].hash = x->h;
      a->reads[slot].epoch = a->write_epoch;
    }
  }
  pc->t_exec_end = rel_ms(t);
  size_t out_cap = a->cfg.tool_out_cap > 0 ? (size_t)a->cfg.tool_out_cap : 12288;
  if (ev_ref && raw_out_len > out_cap &&
      a->cfg.tool_profile != CST_TOOLS_MINIMAL && pc->output && pc->output_len) {
    cst_buf_t brief = {0};
    size_t hcap = pc->output_len < 4096 ? pc->output_len : 4096;
    size_t head = cst_utf8_floor(pc->output, hcap);
    cst_buf_append(&brief, pc->output, head);
    cst_buf_printf(&brief,
                   "\n[truncated bytes=%zu evidence=%s]\n"
                   "(use evidence_read with evidence_id=\"%s\" for byte ranges)\n",
                   raw_out_len, ev_ref, ev_ref);
    if (tail_len)
      cst_buf_append(&brief, tail_copy, tail_len);
    set_output(pc, brief.buf, brief.len, pc->exit_code);
    cst_buf_free(&brief);
  }
  free(ev_ref);
  if (t->hooks && t->hooks->on_tool_result)
    t->hooks->on_tool_result(c, pc->output, pc->output_len, pc->exit_code,
                             t->hooks->userdata);
  if (t->hooks && t->hooks->on_tool_images && pc->nattach > 0)
    t->hooks->on_tool_images(c, pc->attach, pc->nattach, t->hooks->userdata);
  if (pc->status != PC_DENIED) {
    char d[96];
    snprintf(d, sizeof(d), "%sexit=%d bytes=%zu",
             pc->status == PC_DUP ? "skipped duplicate · " : "", pc->exit_code,
             pc->output_len);
    hook_tool(t, "done", c, d);
  }
  emit_call_metrics(t, pc);
}

/* Execute (or refuse) one confirmed call. Irreversible once started. */
static void exec_call(turn_t *t, pcall_t *pc) {
  if (pc->done)
    return;
  exec_t x;
  exec_begin(t, pc, &x);
  if (x.run)
    exec_run(&x, &pc->call);
  exec_end(t, pc, &x);
}

/* Read-only calls that may share a parallel batch. */
static int parallel_ok(const turn_t *t, const pcall_t *pc) {
  if (pc->done || pc->invalid)
    return 0;
  const cst_tool_def_t *def = cst_tool_find(pc->call.name);
  if (!def || !cst_tool_active(&t->a->cfg, def))
    return 0;
  return def->perm == CST_TP_READ ||
         (def->parallel && def->parallel(&pc->call, def->ud));
}

typedef struct {
  exec_t *x;
  const ctl_tool_call_t *c;
  volatile int *cancel;
} par_job_t;

static void par_main(void *p) {
  par_job_t *j = p;
  /* not reset after: the job may run inline on the agent thread */
  os_set_cancel_flag(j->cancel);
  exec_run(j->x, j->c);
}

static void exec_parallel(turn_t *t, int from, int to) {
  exec_t xs[PAR_MAX_HARD];
  par_job_t jobs[PAR_MAX_HARD];
  void *args[PAR_MAX_HARD];
  int n = 0;
  for (int i = from; i < to; i++)
    exec_begin(t, &t->calls[i], &xs[i - from]);
  for (int i = from; i < to; i++) {
    if (!xs[i - from].run)
      continue;
    jobs[n].x = &xs[i - from];
    jobs[n].c = &t->calls[i].call;
    jobs[n].cancel = &t->a->cancel;
    args[n] = &jobs[n];
    n++;
  }
  if (n > 1)
    hook_status(t, "running reads in parallel");
  os_run_parallel(par_main, args, n);
  for (int i = from; i < to; i++)
    exec_end(t, &t->calls[i], &xs[i - from]);
}

/* Calls left after the stream: consecutive read-only calls run together. */
static void exec_pending(turn_t *t) {
  int par = t->a->cfg.tool_profile != CST_TOOLS_MINIMAL;
  for (int i = 0; i < t->ncalls;) {
    int j = i;
    while (par && j < t->ncalls && j - i < par_max_cap() &&
           parallel_ok(t, &t->calls[j]))
      j++;
    if (j - i >= 2) {
      exec_parallel(t, i, j);
      i = j;
    } else {
      exec_call(t, &t->calls[i]);
      i++;
    }
  }
}

/* --- stream routing ------------------------------------------------------ */

static void on_text(turn_t *t, const char *s, size_t n) {
  if (t->stop || !n)
    return;
  cst_buf_append(&t->text, s, n);
  if (t->hooks && t->hooks->on_assistant_delta)
    t->hooks->on_assistant_delta(s, n, t->hooks->userdata);
}

static int is_blank(const char *s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n')
      return 0;
  }
  return 1;
}

static void add_text_call(turn_t *t, const ctl_tool_call_t *c,
                          const char *origin) {
  if (t->stop)
    return;
  if (t->final_pass) {
    t->stop = 1; /* no tools allowed now: keep the text, drop the call */
    return;
  }
  pcall_t *pc = push_call(t);
  if (!pc)
    return;
  copy_call(&pc->call, c);
  if (!pc->call.id[0])
    snprintf(pc->call.id, sizeof(pc->call.id), "%c%d", origin[0],
             t->ncalls);
  pc->origin = origin;
  pc->t_open = cst_protocol_is_ctl(t->proto) ? t->ctl_open_t : rel_ms(t);
  pc->t_ready = rel_ms(t);
  hook_tool(t, "ready", &pc->call, NULL);
  t->saw_ready = 1;
  t->raw_mark = t->raw.len;
  if (cst_protocol_is_eager(t->proto))
    exec_call(t, &t->calls[t->ncalls - 1]);
}

static void on_ctl(const ctl_event_t *ev, void *ud) {
  turn_t *t = ud;
  switch (ev->type) {
  case CTL_EV_TEXT:
    if (t->saw_ready && !is_blank(ev->text, ev->text_len)) {
      /* prose after a confirmed call: likely an invented result. Stop. */
      t->stop = 1;
      return;
    }
    on_text(t, ev->text, ev->text_len);
    break;
  case CTL_EV_CALL_OPEN:
    t->ctl_open_t = rel_ms(t);
    if (!t->stop)
      hook_tool(t, "open", ev->call, NULL);
    break;
  case CTL_EV_ARG:
    if (!t->stop)
      hook_tool(t, "arg", ev->call, NULL);
    break;
  case CTL_EV_CALL_READY:
    add_text_call(t, ev->call, "ctl");
    break;
  case CTL_EV_ERROR:
    t->parse_error = 1;
    snprintf(t->perr, sizeof(t->perr), "%s", ev->error ? ev->error : "ctl");
    break;
  default:
    break;
  }
}

static void on_mm(const ctl_event_t *ev, void *ud) {
  turn_t *t = ud;
  switch (ev->type) {
  case CTL_EV_TEXT:
    on_text(t, ev->text, ev->text_len);
    break;
  case CTL_EV_CALL_OPEN:
  case CTL_EV_ARG:
    hook_tool(t, ev->type == CTL_EV_ARG ? "arg" : "open", ev->call, NULL);
    break;
  case CTL_EV_CALL_READY:
    /* native modes: XML is only a fallback when no native call came in */
    if (cst_protocol_is_native(t->proto) && t->n_native > 0)
      return;
    add_text_call(t, ev->call, "xml");
    break;
  case CTL_EV_ERROR:
    t->parse_error = 1;
    snprintf(t->perr, sizeof(t->perr), "%s", ev->error ? ev->error : "xml");
    break;
  default:
    break;
  }
}

static void feed_visible(turn_t *t, const char *data, size_t len) {
  /* cut after each '\n' and '>': a call only becomes ready there, and
   * raw_mark must not take in what follows it in the same chunk */
  while (len && !t->stop) {
    size_t n = 0;
    while (n < len && data[n] != '\n' && data[n] != '>')
      n++;
    if (n < len)
      n++;
    cst_buf_append(&t->raw, data, n);
    if (t->ctl)
      ctl_parser_feed(t->ctl, data, n);
    else if (t->mm)
      mm_scan_feed(t->mm, data, n);
    data += n;
    len -= n;
  }
}

static void think_out(turn_t *t, const char *s, size_t n) {
  if (n && t->a->caps.reasoning_passback)
    cst_buf_append(&t->think, s, n);
  if (t->hooks && t->hooks->on_think_delta && n)
    t->hooks->on_think_delta(s, n, t->hooks->userdata);
}

/* Strip <think>...</think> (MiniMax inline / reasoning_content wrapper). */
static void on_delta(const char *data, size_t len, void *ud) {
  turn_t *t = ud;
  for (size_t i = 0; i < len; i++) {
    char c = data[i];
    const char *want = t->in_think ? "</think>" : "<think>";
    size_t wl = strlen(want);
    if (t->taglen == 0 && c != '<') {
      /* the whole run up to the next '<' in one call: byte by byte, a
       * front end would get every CJK character in three invalid pieces */
      size_t j = i + 1;
      while (j < len && data[j] != '<')
        j++;
      if (t->in_think)
        think_out(t, data + i, j - i);
      else
        feed_visible(t, data + i, j - i);
      i = j - 1;
      continue;
    }
    t->tagbuf[t->taglen++] = c;
    if (t->taglen <= wl && strncmp(want, t->tagbuf, t->taglen) == 0) {
      if (t->taglen == wl) {
        t->in_think = !t->in_think;
        t->taglen = 0;
      }
      continue;
    }
    /* not a tag: flush all but a possible new '<' start */
    size_t flush = t->taglen;
    int restart = 0;
    if (c == '<' && t->taglen > 1) {
      flush--;
      restart = 1;
    }
    if (t->in_think)
      think_out(t, t->tagbuf, flush);
    else
      feed_visible(t, t->tagbuf, flush);
    t->taglen = 0;
    if (restart)
      t->tagbuf[t->taglen++] = '<';
  }
}

/* A native call starts: release prose still held by the <think> splitter or
 * the XML scanner so it reaches the UI before the tool card. */
static void flush_held_text(turn_t *t) {
  if (t->taglen && !t->in_think) {
    feed_visible(t, t->tagbuf, t->taglen);
    t->taglen = 0;
  }
  if (t->mm)
    mm_scan_finish(t->mm);
}

static void on_native_open(int index, const char *id, const char *name,
                           void *ud) {
  turn_t *t = ud;
  flush_held_text(t);
  t->native_opened = 1;
  if (index >= 0 && index < 64)
    t->native_open_t[index] = rel_ms(t);
  ctl_tool_call_t tmp;
  memset(&tmp, 0, sizeof(tmp));
  snprintf(tmp.id, sizeof(tmp.id), "%s", id ? id : "");
  snprintf(tmp.name, sizeof(tmp.name), "%s", name ? name : "");
  hook_tool(t, "open", &tmp, NULL);
}

static void on_native_tool(const char *id, const char *name,
                           const char *args_json, const char *extra_json,
                           void *ud) {
  turn_t *t = ud;
  if (!name || t->final_pass)
    return;
  pcall_t *pc = push_call(t);
  if (!pc)
    return;
  int idx = t->n_native++;
  if (cst_tool_call_from_native(&pc->call, id, name, args_json) != 0)
    pc->invalid = 1;
  if (!pc->call.id[0])
    snprintf(pc->call.id, sizeof(pc->call.id), "call_%d_%d", t->step, idx + 1);
  pc->raw_args = strdup(args_json && !pc->invalid ? args_json : "{}");
  /* Gemini signs each call; the blob must come back verbatim on replay. */
  if (extra_json && extra_json[0])
    pc->extra = strdup(extra_json);
  pc->origin = "native";
  pc->t_open = idx < 64 && t->native_open_t[idx] > 0 ? t->native_open_t[idx]
                                                      : rel_ms(t);
  pc->t_ready = rel_ms(t);
  hook_tool(t, "ready", &pc->call, NULL);
  if (t->proto == CST_PROTO_NATIVE_INC)
    exec_call(t, &t->calls[t->ncalls - 1]);
}

/* --- persistence --------------------------------------------------------- */

static char *meta_json(const char *kind, cst_protocol_t p) {
  cJSON *o = cJSON_CreateObject();
  if (kind)
    cJSON_AddStringToObject(o, "kind", kind);
  cJSON_AddStringToObject(o, "protocol", cst_protocol_name(p));
  char *s = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  return s;
}

/* Attach the trajectory anchors (turn/step/ts) to every persisted message.
 * Existing values win, so callers that know better can pre-set them. */
static void meta_augment(cst_agent_t *a, char **meta) {
  cJSON *o = *meta && (*meta)[0] ? cJSON_Parse(*meta) : NULL;
  if (!cJSON_IsObject(o)) {
    cJSON_Delete(o);
    o = cJSON_CreateObject();
  }
  if (!o)
    return;
  if (!cJSON_GetObjectItemCaseSensitive(o, "turn"))
    cJSON_AddNumberToObject(o, "turn", a ? a->turn_no : 0);
  if (!cJSON_GetObjectItemCaseSensitive(o, "step"))
    cJSON_AddNumberToObject(o, "step", a ? a->cur_step : 0);
  if (!cJSON_GetObjectItemCaseSensitive(o, "ts"))
    cJSON_AddNumberToObject(o, "ts", os_wall_ms());
  char *s = cJSON_PrintUnformatted(o);
  if (s) {
    free(*meta);
    *meta = s;
  }
  cJSON_Delete(o);
}

static void append_msg_full(cst_agent_t *a, cst_role_t role,
                            const char *content, const char *tool_id,
                            const char *tool_name, const char *tool_calls_json,
                            char *meta, const cst_attachment_t *attach,
                            int nattach, const char *reasoning) {
  meta_augment(a, &meta);
  cst_message_t m;
  memset(&m, 0, sizeof(m));
  m.role = role;
  m.content = (char *)(content ? content : "");
  m.reasoning = (char *)reasoning;
  if (tool_id)
    snprintf(m.tool_call_id, sizeof(m.tool_call_id), "%s", tool_id);
  if (tool_name)
    snprintf(m.tool_name, sizeof(m.tool_name), "%s", tool_name);
  m.tool_calls_json = (char *)tool_calls_json;
  m.meta_json = meta;
  if (attach && nattach > 0) {
    m.attach = cst_attachments_dup(attach, nattach);
    m.nattach = m.attach ? nattach : 0;
  }
  cst_session_append(a->session, &m);
  cst_attachments_free(m.attach, m.nattach);
  free(meta);
}

static void append_msg(cst_agent_t *a, cst_role_t role, const char *content,
                       const char *tool_id, const char *tool_name,
                       const char *tool_calls_json, char *meta) {
  append_msg_full(a, role, content, tool_id, tool_name, tool_calls_json, meta,
                  NULL, 0, NULL);
}

/* Drain finished jobs into a user note the model will see next. */
static void inject_job_completions(cst_agent_t *a, cst_protocol_t proto) {
  if (!a || a->cfg.depth || !a->cfg.runtime)
    return;
  cst_job_completion_t comps[64];
  cst_buf_t note = {0};
  int total = 0;
  int n;
  while ((n = cst_runtime_take_completions(a->cfg.runtime, comps, 64)) > 0) {
    if (total == 0)
      cst_buf_puts(&note, "[cst] Background jobs finished:\n");
    for (int i = 0; i < n; i++) {
      cst_buf_printf(&note, "- job %s (%s) %s exit=%d", comps[i].id,
                     comps[i].kind[0] ? comps[i].kind : "?", comps[i].status,
                     comps[i].exit_code);
      if (comps[i].ms > 0)
        cst_buf_printf(&note, " %.1fs", comps[i].ms / 1000.0);
      if (comps[i].summary[0])
        cst_buf_printf(&note, " — %s", comps[i].summary);
      cst_buf_puts(&note, "\n");
    }
    total += n;
  }
  int dropped = cst_runtime_take_dropped_completions(a->cfg.runtime);
  if (total > 0)
    cst_buf_puts(&note,
                 "These background jobs are done; do not job_wait for them again. "
                 "Use job_read or evidence_read(evidence_id) only if you still "
                 "need full output.\n");
  if (dropped > 0)
    cst_buf_printf(&note,
                   "[cst] %d earlier background completion notices were dropped "
                   "from the queue; run task_state to inspect their final status.\n",
                   dropped);
  if (total == 0 && dropped == 0) {
    cst_buf_free(&note);
    return;
  }
  append_msg(a, CST_ROLE_USER, note.buf ? note.buf : "", NULL, NULL, NULL,
             meta_json("job_completions", proto));
  cst_buf_free(&note);
}

/* An assistant reply. Reasoning is always persisted so the history and the
 * trajectory keep it; whether it goes back to the provider is decided by
 * reasoning_passback when the next request is built. */
static void append_reply(turn_t *t, const char *content,
                         const char *tool_calls_json, char *meta) {
  const char *r = t->think.len ? t->think.buf : NULL;
  append_msg_full(t->a, CST_ROLE_ASSISTANT, content, NULL, NULL,
                  tool_calls_json, meta, NULL, 0, r);
}

static char *build_tool_calls_json(const turn_t *t) {
  cJSON *arr = cJSON_CreateArray();
  for (int i = 0; i < t->ncalls; i++) {
    const pcall_t *pc = &t->calls[i];
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", pc->call.id);
    cJSON_AddStringToObject(o, "type", "function");
    cJSON *fn = cJSON_AddObjectToObject(o, "function");
    cJSON_AddStringToObject(fn, "name", pc->call.name);
    if (pc->raw_args) {
      cJSON_AddStringToObject(fn, "arguments", pc->raw_args);
    } else {
      cJSON *args = cJSON_CreateObject();
      for (int k = 0; k < pc->call.nargs; k++)
        cJSON_AddStringToObject(args, pc->call.args[k].key,
                                pc->call.args[k].value ? pc->call.args[k].value
                                                       : "");
      char *s = cJSON_PrintUnformatted(args);
      cJSON_Delete(args);
      cJSON_AddStringToObject(fn, "arguments", s ? s : "{}");
      free(s);
    }
    /* Echo the provider's signature blob on the call itself (Gemini puts
     * thought_signature in tool_calls[i].extra_content and 400s without it). */
    if (pc->extra) {
      cJSON *ex = cJSON_Parse(pc->extra);
      if (ex)
        cJSON_AddItemToObject(o, "extra_content", ex);
    }
    cJSON_AddItemToArray(arr, o);
  }
  char *s = cJSON_PrintUnformatted(arr);
  cJSON_Delete(arr);
  return s;
}

static void persist_calls(turn_t *t) {
  cst_agent_t *a = t->a;
  if (cst_protocol_is_text(t->proto)) {
    size_t n = t->stop ? t->raw_mark : t->raw.len;
    char *raw = malloc(n + 1);
    if (raw) {
      memcpy(raw, t->raw.buf ? t->raw.buf : "", n);
      raw[n] = 0;
    }
    append_reply(t, raw ? raw : "", NULL, meta_json(NULL, t->proto));
    free(raw);
    for (int i = 0; i < t->ncalls; i++) {
      pcall_t *pc = &t->calls[i];
      char *frame = agent_result_frame(pc->call.id, pc->exit_code,
                                 pc->output ? pc->output : "", pc->output_len,
                                 a->cfg.tool_out_cap);
      append_msg(a, CST_ROLE_USER, frame, pc->call.id, pc->call.name, NULL,
                 meta_json("tool_result", t->proto));
      free(frame);
    }
    return;
  }
  char *tcj = build_tool_calls_json(t);
  append_reply(t, t->text.buf ? agent_trim_left(t->text.buf) : "", tcj,
               meta_json(NULL, t->proto));
  free(tcj);
  for (int i = 0; i < t->ncalls; i++) {
    pcall_t *pc = &t->calls[i];
    cst_buf_t b = {0};
    cst_buf_printf(&b, "[tool %s id=%s exit=%d]\n", pc->call.name, pc->call.id,
                   pc->exit_code);
    cst_buf_append(&b, pc->output ? pc->output : "", pc->output_len);
    append_msg_full(a, CST_ROLE_TOOL, b.buf, pc->call.id, pc->call.name, NULL,
                    meta_json(NULL, t->proto), pc->attach, pc->nattach, NULL);
    cst_buf_free(&b);
  }
}

/* --- agent lifecycle ----------------------------------------------------- */

/* How many turns a transcript already holds. Uses meta.turn when present and
 * falls back to counting plain user messages for sessions from older builds,
 * so turn numbers stay session-local after switching or restarting. */
static int session_turn_count(cst_session_t *s) {
  if (!s)
    return 0;
  int max_turn = 0;
  int plain = 0;
  int n = cst_session_count(s);
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (!m || m->role == CST_ROLE_SYSTEM)
      continue;
    if (m->role == CST_ROLE_USER && !m->tool_call_id[0] &&
        !cst_message_is_note(m))
      plain++;
    if (!m->meta_json || !m->meta_json[0])
      continue;
    cJSON *o = cJSON_Parse(m->meta_json);
    const cJSON *t = o ? cJSON_GetObjectItemCaseSensitive(o, "turn") : NULL;
    if (cJSON_IsNumber(t) && t->valuedouble > max_turn)
      max_turn = (int)t->valuedouble;
    cJSON_Delete(o);
  }
  return max_turn > plain ? max_turn : plain;
}

int cst_agent_current_turn(const cst_agent_t *a) { return a ? a->turn_no : 0; }

void cst_agent_session_id(const cst_agent_t *a, char *out, size_t out_sz) {
  if (!out || !out_sz)
    return;
  out[0] = 0;
  if (!a)
    return;
  if (cst_agent_store_id_of_path(a->cfg.session_path, out, out_sz) != 0)
    out[0] = 0;
}

const char *cst_agent_session_path(const cst_agent_t *a) {
  return a && a->session ? cst_session_path(a->session) : NULL;
}

void cst_agent_pending_clear(cst_agent_t *a) {
  if (!a)
    return;
  for (int i = 0; i < a->npending; i++) {
    if (a->pending[i].deferred == 2)
      free(a->pending[i].data);
  }
  free(a->pending);
  a->pending = NULL;
  a->npending = a->cappending = 0;
}

int cst_agent_pending_count(const cst_agent_t *a) { return a ? a->npending : 0; }

int cst_agent_pending_describe(const cst_agent_t *a, int i, char *out,
                               size_t out_sz) {
  if (!a || !out || i < 0 || i >= a->npending)
    return -1;
  const pending_attach_t *p = &a->pending[i];
  if (p->deferred && p->source_path[0]) {
    char desc[128];
    cst_attach_describe(&p->att, desc, sizeof(desc));
    snprintf(out, out_sz, "%s (from %s)", desc, p->source_path);
    return 0;
  }
  cst_attach_describe(&p->att, out, out_sz);
  return 0;
}

int cst_agent_sees_images(const cst_agent_t *a) {
  if (!a)
    return 0;
  cst_model_caps_t c;
  cst_model_caps(a->cfg.provider, a->cfg.api_base, a->cfg.model, &c);
  if (c.vision == 0 ||
      (a->images_off && strcmp(a->images_off_model, a->cfg.model) == 0))
    return 0;
  return c.vision;
}

/* Room for one more picked image: the session to store it in, or NULL. */
static const char *pending_room(cst_agent_t *a, long long *total, char *err,
                                size_t err_sz) {
  if (a->npending >= CST_ATTACH_MAX_COUNT) {
    snprintf(err, err_sz, "at most %d images per message", CST_ATTACH_MAX_COUNT);
    return NULL;
  }
  *total = 0;
  for (int i = 0; i < a->npending; i++)
    *total += a->pending[i].att.bytes;
  if (*total >= CST_ATTACH_MAX_TOTAL) {
    snprintf(err, err_sz, "the images already picked fill %d MB",
             (int)(CST_ATTACH_MAX_TOTAL >> 20));
    return NULL;
  }
  const char *session = cst_agent_session_path(a);
  if (!session || !session[0]) {
    snprintf(err, err_sz, "no session to store the image in");
    return NULL;
  }
  return session;
}

static int pending_push(cst_agent_t *a, const pending_attach_t *it) {
  if (a->npending >= a->cappending) {
    int nc = a->cappending ? a->cappending * 2 : 4;
    if (nc > CST_ATTACH_MAX_COUNT)
      nc = CST_ATTACH_MAX_COUNT;
    pending_attach_t *p =
        realloc(a->pending, (size_t)nc * sizeof(*a->pending));
    if (!p)
      return -1;
    a->pending = p;
    a->cappending = nc;
  }
  a->pending[a->npending++] = *it;
  return 0;
}

static int pending_add(cst_agent_t *a, cst_attachment_t *one, long long total,
                       char *err, size_t err_sz) {
  if (!one)
    return -1;
  int rc = 0;
  if (one->bytes > CST_ATTACH_MAX_TOTAL - total) {
    snprintf(err, err_sz, "the images together exceed %d MB",
             (int)(CST_ATTACH_MAX_TOTAL >> 20));
    rc = -1;
  } else {
    pending_attach_t it;
    memset(&it, 0, sizeof(it));
    it.att = *one;
    if (pending_push(a, &it) != 0) {
      snprintf(err, err_sz, "out of memory");
      rc = -1;
    }
  }
  cst_attach_free(one);
  return rc;
}

int cst_agent_attach_file(cst_agent_t *a, const char *path, char *err,
                          size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!a || !path || !path[0]) {
    snprintf(err, err_sz, "no file to attach");
    return -1;
  }
  long long total;
  const char *session = pending_room(a, &total, err, err_sz);
  if (!session)
    return -1;
  char full[OS_PATH_MAX];
  if (os_realpath(path, full, sizeof(full)) != 0)
    snprintf(full, sizeof(full), "%s", path);
  return pending_add(a, cst_attach_import_file(session, full, err, err_sz),
                     total, err, err_sz);
}

int cst_agent_attach_bytes(cst_agent_t *a, const char *name, const char *data,
                           size_t n, char *err, size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!a) {
    snprintf(err, err_sz, "no agent");
    return -1;
  }
  long long total;
  const char *session = pending_room(a, &total, err, err_sz);
  if (!session)
    return -1;
  return pending_add(
      a, cst_attach_import_bytes_auto(session, name, data, n, err, err_sz),
      total, err, err_sz);
}

int cst_agent_defer_file(cst_agent_t *a, const char *path, char *err,
                         size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!a || !path || !path[0]) {
    snprintf(err, err_sz, "no file to attach");
    return -1;
  }
  long long total = 0;
  if (!pending_room(a, &total, err, err_sz))
    return -1;
  char full[OS_PATH_MAX];
  if (os_realpath(path, full, sizeof(full)) != 0)
    snprintf(full, sizeof(full), "%s", path);
  cst_attach_source_t src;
  char why[256];
  if (cst_attach_probe_source(full, &src, why, sizeof(why)) != 0) {
    snprintf(err, err_sz, "%.300s: %.200s", path, why);
    return -1;
  }
  if ((long long)src.size > CST_ATTACH_MAX_TOTAL - total) {
    snprintf(err, err_sz, "the files together exceed %d MB",
             (int)(CST_ATTACH_MAX_TOTAL >> 20));
    return -1;
  }
  pending_attach_t it;
  memset(&it, 0, sizeof(it));
  it.deferred = 1;
  snprintf(it.source_path, sizeof(it.source_path), "%s", full);
  it.source = src;
  const char *leaf = full;
  for (const char *p = full; *p; p++)
    if (*p == '/' || *p == '\\')
      leaf = p + 1;
  snprintf(it.att.name, sizeof(it.att.name), "%.255s", leaf);
  snprintf(it.att.mime, sizeof(it.att.mime), "%s", src.mime);
  snprintf(it.att.origin, sizeof(it.att.origin), "user");
  snprintf(it.att.detail, sizeof(it.att.detail), "auto");
  it.att.bytes = src.size;
  it.att.width = src.width;
  it.att.height = src.height;
  if (pending_push(a, &it) != 0) {
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  return 0;
}

int cst_agent_defer_bytes(cst_agent_t *a, const char *name, const char *data,
                          size_t n, char *err, size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!a) {
    snprintf(err, err_sz, "no agent");
    return -1;
  }
  if (!data || !n) {
    snprintf(err, err_sz, "the file is empty");
    return -1;
  }
  long long total = 0;
  if (!pending_room(a, &total, err, err_sz))
    return -1;
  char mime[32];
  if (cst_attach_sniff(data, n, mime, sizeof(mime)) != 0) {
    snprintf(err, err_sz,
             "not a supported image (PNG, JPEG, GIF, WebP or BMP; "
             "checked by content, not by extension)");
    return -1;
  }
  if (n > CST_ATTACH_MAX_BYTES ||
      (long long)n > CST_ATTACH_MAX_TOTAL - total) {
    snprintf(err, err_sz, "the images together exceed %d MB",
             (int)(CST_ATTACH_MAX_TOTAL >> 20));
    return -1;
  }
  pending_attach_t it;
  memset(&it, 0, sizeof(it));
  it.deferred = 2;
  it.data = malloc(n);
  if (!it.data) {
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  memcpy(it.data, data, n);
  it.data_len = n;
  snprintf(it.att.name, sizeof(it.att.name), "%s",
           name && name[0] ? name : "clipboard.png");
  snprintf(it.att.mime, sizeof(it.att.mime), "%s", mime);
  snprintf(it.att.origin, sizeof(it.att.origin), "user");
  snprintf(it.att.detail, sizeof(it.att.detail), "auto");
  it.att.bytes = (long long)n;
  cst_attach_dimensions(data, n, &it.att.width, &it.att.height);
  if (pending_push(a, &it) != 0) {
    free(it.data);
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  return 0;
}

typedef struct {
  cst_agent_t *a;
  const cst_agent_hooks_t *hooks;
  int index, count;
  char name[256];
  long long base, span, batch_total;
} attach_progress_t;

static int attach_io_cancelled(void *ud) {
  attach_progress_t *p = ud;
  return p->a->cancel != 0;
}

static void attach_io_progress(long long done, long long total, void *ud) {
  attach_progress_t *p = ud;
  if (!p->hooks || !p->hooks->on_attach_progress)
    return;
  long long local;
  if (total <= 0)
    local = 0;
  else if (done >= total)
    local = p->span;
  else
    local = (long long)((double)done * (double)p->span / (double)total);
  if (local < 0)
    local = 0;
  if (local > p->span)
    local = p->span;
  p->hooks->on_attach_progress(p->index, p->count, p->name, p->base + local,
                               p->batch_total, p->hooks->userdata);
}

static void attach_progress_notify(const cst_agent_hooks_t *hooks, int index,
                                   int count, const char *name, long long done,
                                   long long total) {
  if (hooks && hooks->on_attach_progress)
    hooks->on_attach_progress(index, count, name, done, total,
                              hooks->userdata);
}

int cst_agent_prepare_pending(cst_agent_t *a, const cst_agent_hooks_t *hooks,
                              char *err, size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!a) {
    snprintf(err, err_sz, "no agent");
    return -1;
  }
  int nd = 0;
  long long batch_total = 0;
  for (int i = 0; i < a->npending; i++) {
    if (!a->pending[i].deferred)
      continue;
    nd++;
    long long s = a->pending[i].deferred == 2
                      ? (long long)a->pending[i].data_len
                      : a->pending[i].source.size * 2;
    batch_total += s > 0 ? s : 1;
  }
  if (nd == 0)
    return 0;
  const char *session = cst_agent_session_path(a);
  if (!session || !session[0]) {
    snprintf(err, err_sz, "no session to store the files in");
    return -1;
  }
  cst_attachment_t *imported = calloc((size_t)nd, sizeof(*imported));
  if (!imported) {
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  char cleanup[CST_ATTACH_MAX_COUNT][OS_PATH_MAX];
  int ok = 0;
  long long base = 0;
  for (int i = 0; i < a->npending; i++) {
    pending_attach_t *p = &a->pending[i];
    if (!p->deferred)
      continue;
    const char *path = p->source_path;
    const char *leaf = path;
    if (p->deferred == 1) {
      for (const char *q = path; *q; q++)
        if (*q == '/' || *q == '\\')
          leaf = q + 1;
    } else {
      leaf = p->att.name;
    }
    long long span = p->deferred == 2 ? (long long)p->data_len
                                      : p->source.size * 2;
    if (span < 1)
      span = 1;
    attach_progress_t pc;
    memset(&pc, 0, sizeof(pc));
    pc.a = a;
    pc.hooks = hooks;
    pc.index = ok;
    pc.count = nd;
    snprintf(pc.name, sizeof(pc.name), "%.255s", leaf);
    pc.base = base;
    pc.span = span;
    pc.batch_total = batch_total;
    if (hooks && hooks->on_attach_progress)
      hooks->on_attach_progress(pc.index, pc.count, pc.name, pc.base,
                                pc.batch_total, hooks->userdata);
    if (a->cancel) {
      snprintf(err, err_sz, "cancelled");
      goto fail;
    }
    cst_attach_io_t io;
    memset(&io, 0, sizeof(io));
    io.ud = &pc;
    io.cancelled = attach_io_cancelled;
    io.progress = attach_io_progress;
    char ierr[256] = "";
    cst_attachment_t *one = NULL;
    if (p->deferred == 1) {
      char verr[256];
      if (cst_attach_verify_source(path, &p->source, verr, sizeof(verr)) !=
          0) {
        snprintf(err, err_sz, "cannot attach %.300s: %s; path kept for retry",
                 path, verr);
        goto fail;
      }
      one = cst_attach_import_file_io(session, path, &io, ierr, sizeof(ierr));
    } else {
      one = cst_attach_import_bytes_io(session, p->att.name, p->data,
                                       p->data_len, &io, ierr, sizeof(ierr));
    }
    if (!one) {
      if (a->cancel)
        snprintf(err, err_sz, "cancelled");
      else if (p->deferred == 1)
        snprintf(err, err_sz, "cannot attach %.300s: %s; path kept for retry",
                 path, ierr[0] ? ierr : "import failed");
      else
        snprintf(err, err_sz, "cannot attach %.300s: %s", p->att.name,
                 ierr[0] ? ierr : "import failed");
      goto fail;
    }
    if (p->deferred == 1 && strcmp(one->mime, p->source.mime) != 0) {
      char full[OS_PATH_MAX];
      if (cst_attach_full_path(session, one, full, sizeof(full)) == 0)
        remove(full);
      cst_attach_free(one);
      snprintf(err, err_sz,
               "cannot attach %.300s: source file changed while attaching; path "
               "kept for retry",
               path);
      goto fail;
    }
    char full[OS_PATH_MAX];
    if (cst_attach_full_path(session, one, full, sizeof(full)) != 0 ||
        snprintf(cleanup[ok], sizeof(cleanup[ok]), "%s", full) >=
            (int)sizeof(cleanup[ok])) {
      if (cst_attach_full_path(session, one, full, sizeof(full)) == 0)
        remove(full);
      cst_attach_free(one);
      snprintf(err, err_sz,
               "cannot attach %.300s: attachment path is too long; path kept for "
               "retry",
               path);
      goto fail;
    }
    imported[ok] = *one;
    cst_attach_free(one);
    ok++;
    base += span;
    if (hooks && hooks->on_attach_progress)
      hooks->on_attach_progress(pc.index, pc.count, pc.name, base,
                                batch_total, hooks->userdata);
  }
  if (a->cancel) {
    snprintf(err, err_sz, "cancelled");
    goto fail;
  }
  pending_attach_t *fresh = calloc((size_t)a->npending, sizeof(*fresh));
  if (!fresh) {
    snprintf(err, err_sz, "out of memory");
    goto fail;
  }
  int j = 0;
  for (int i = 0; i < a->npending; i++) {
    fresh[i] = a->pending[i];
    if (fresh[i].deferred) {
      if (fresh[i].deferred == 2) {
        free(fresh[i].data);
        fresh[i].data = NULL;
        fresh[i].data_len = 0;
      }
      fresh[i].deferred = 0;
      fresh[i].att = imported[j++];
      fresh[i].source_path[0] = 0;
      memset(&fresh[i].source, 0, sizeof(fresh[i].source));
    }
  }
  free(a->pending);
  a->pending = fresh;
  a->cappending = a->npending;
  free(imported);
  attach_progress_notify(hooks, -1, nd, NULL, 0, 0);
  return 0;
fail:
  for (int i = 0; i < ok; i++)
    remove(cleanup[i]);
  free(imported);
  attach_progress_notify(hooks, -1, nd, NULL, 0, 0);
  return -1;
}

/* The stored name of a pending attachment: the window serves the file from the
 * session's attachment directory while the message is still being written.
 * Deferred files are not stored yet, so they have no name to serve. */
const char *cst_agent_pending_rel(const cst_agent_t *a, int i) {
  if (!a || i < 0 || i >= a->npending)
    return NULL;
  if (a->pending[i].deferred || !a->pending[i].att.rel[0])
    return NULL;
  return a->pending[i].att.rel;
}

int cst_agent_pending_is_image(const cst_agent_t *a, int i) {
  if (!a || i < 0 || i >= a->npending)
    return 0;
  return cst_attach_is_image(&a->pending[i].att);
}

const char *cst_agent_todo(const cst_agent_t *a) { return a ? a->todo : NULL; }

const char *cst_agent_notes(const cst_agent_t *a) {
  return a ? a->notes : NULL;
}

long cst_agent_last_prompt_tokens(const cst_agent_t *a) {
  return a ? a->last_prompt_tokens : 0;
}

void cst_agent_reload_notes(cst_agent_t *a) {
  if (!a)
    return;
  free(a->notes);
  a->notes = NULL;
  const char *e = hermit_getenv("NO_PROJECT_NOTES");
  if (e && e[0] == '1')
    return;
  static const char *const names[] = {"AGENTS.md", "CLAUDE.md", "CST.md"};
  cst_buf_t merged = {0};
  size_t nfiles = 0;
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    char p[4200];
    snprintf(p, sizeof(p), "%s/%s", a->cfg.workspace_root, names[i]);
    FILE *fp = fopen(p, "rb");
    if (!fp)
      continue;
    cst_buf_t b = {0};
    char tmp[4096];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), fp)) > 0 &&
           merged.len < PROJECT_NOTES_MAX)
      cst_buf_append(&b, tmp, n);
    fclose(fp);
    if (b.len && b.buf) {
      size_t clean_len = 0;
      size_t bom = cst_bom_len(b.buf, b.len);
      char *clean = cst_utf8_sanitize(b.buf + bom, b.len - bom, &clean_len);
      if (clean && clean[0]) {
        if (nfiles++)
          cst_buf_puts(&merged, "\n\n---\n\n");
        if (strlen(names[i]) > 0 && nfiles > 1)
          cst_buf_printf(&merged, "[from %s]\n", names[i]);
        size_t room = merged.len < PROJECT_NOTES_MAX
                          ? PROJECT_NOTES_MAX - merged.len
                          : 0;
        size_t put = (size_t)clean_len < room ? (size_t)clean_len : room;
        cst_buf_append(&merged, clean, cst_utf8_floor(clean, put));
      }
      free(clean);
    }
    cst_buf_free(&b);
  }
  if (merged.len)
    a->notes = cst_buf_steal(&merged);
  cst_buf_free(&merged);
}

/* Latest todo_write result in the session (tool output lists `[ ] x`). */
/* Rough context size of a reopened session until the next real usage
 * report (about 4 bytes per token). */
static void estimate_tokens(cst_agent_t *a) {
  size_t bytes = 0;
  cst_session_lock(a->session);
  for (int i = 0; i < cst_session_count(a->session); i++) {
    const cst_message_t *m = cst_session_get(a->session, i);
    bytes += (m->content ? strlen(m->content) : 0) +
             (m->tool_calls_json ? strlen(m->tool_calls_json) : 0);
  }
  cst_session_unlock(a->session);
  a->last_prompt_tokens = (long)(bytes / 4);
}

static void restore_todo(cst_agent_t *a) {
  free(a->todo);
  a->todo = NULL;
  cst_session_lock(a->session);
  int n = cst_session_count(a->session);
  for (int i = n - 1; i >= 0; i--) {
    const cst_message_t *m = cst_session_get(a->session, i);
    if (!m || strcmp(m->tool_name, "todo_write") != 0 || !m->content)
      continue;
    cst_buf_t b = {0};
    const char *p = m->content;
    while (*p) {
      const char *e = strchr(p, '\n');
      size_t len = e ? (size_t)(e - p) : strlen(p);
      if (len >= 3 && p[0] == '[' && p[2] == ']' &&
          (p[1] == ' ' || p[1] == 'x' || p[1] == '~')) {
        cst_buf_append(&b, p, len);
        cst_buf_puts(&b, "\n");
      }
      if (!e)
        break;
      p = e + 1;
    }
    if (b.len) {
      a->todo = cst_buf_steal(&b);
      break;
    }
    cst_buf_free(&b);
  }
  cst_session_unlock(a->session);
}

int cst_agent_undo(cst_agent_t *a, char *report, size_t report_sz) {
  if (!a || !report || !report_sz)
    return -1;
  char sid[256];
  cst_agent_session_id(a, sid, sizeof(sid));
  int rc = cst_undo_restore_last(a->cfg.workspace_root, sid, report,
                                 report_sz);
  if (rc == 0)
    a->write_epoch++;
  return rc;
}

cst_perms_t *cst_agent_perms(cst_agent_t *a) { return a ? a->perms : NULL; }

/* Drop the last user prompt and everything after it; returns the prompt. */
char *cst_agent_rewind_last_turn(cst_agent_t *a) {
  if (!a || !a->session)
    return NULL;
  cst_session_t *s = a->session;
  cst_session_lock(s);
  int n = cst_session_count(s), idx = -1;
  for (int i = n - 1; i > 0; i--) {
    const cst_message_t *m = cst_session_get(s, i);
    if (m->role == CST_ROLE_USER && !m->tool_call_id[0] && m->content &&
        !msg_is_note(m) &&
        strncmp(m->content, "[session compacted", 18) != 0) {
      idx = i;
      break;
    }
  }
  char *prompt = idx > 0 ? strdup(cst_session_get(s, idx)->content) : NULL;
  int nimg = 0;
  cst_attachment_t *imgs = NULL;
  if (prompt) {
    const cst_message_t *m = cst_session_get(s, idx);
    imgs = cst_attachments_dup(m->attach, m->nattach);
    nimg = imgs ? m->nattach : 0;
  }
  cst_session_unlock(s);
  if (!prompt)
    return NULL;
  if (cst_session_rewrite(s, cst_session_get(s, 0), idx) != 0) {
    free(prompt);
    cst_attachments_free(imgs, nimg);
    return NULL;
  }
  /* the prompt's images go back to the queue with its text */
  for (int i = 0; i < nimg && a->npending < CST_ATTACH_MAX_COUNT; i++) {
    pending_attach_t it;
    memset(&it, 0, sizeof(it));
    it.att = imgs[i];
    if (pending_push(a, &it) != 0)
      break;
  }
  cst_attachments_free(imgs, nimg);
  a->write_epoch++;
  return prompt;
}

int cst_agent_undo_available(const cst_agent_t *a) {
  if (!a)
    return 0;
  char sid[256];
  cst_agent_session_id(a, sid, sizeof(sid));
  return cst_undo_count(a->cfg.workspace_root, sid);
}

/* --- frozen system prompt ------------------------------------------------
 * Every request starts with the session's system message. It is written
 * once (Build mode, the state at that moment) and changes only at a rebase;
 * later changes reach the model as persisted notes appended to the history,
 * which keeps the cached prefix intact. */


static void state_now(const cst_agent_t *a, pstate_t *s) {
  memset(s, 0, sizeof(*s));
  s->plan = a->cfg.plan_mode;
  if (a->cfg.runtime && !a->cfg.depth)
    cst_runtime_flags(a->cfg.runtime, &s->ro, &s->del, &s->paused);
  snprintf(s->approval, sizeof(s->approval), "%s", agent_approval_desc(&a->cfg));
  snprintf(s->mode, sizeof(s->mode), "%s", cst_mode_name(a->cfg.mode));
  agent_git_branch(a->cfg.workspace_root, s->branch, sizeof(s->branch));
  agent_today(s->day, sizeof(s->day));
  if (a->notes && a->notes[0])
    snprintf(s->notes, sizeof(s->notes), "%016llx",
             (unsigned long long)cst_fnv1a64(CST_FNV_INIT, a->notes,
                                             strlen(a->notes)));
  uint64_t sk = 0, rl = 0;
  if (cst_tool_active(&a->cfg, cst_tool_find("skill"))) {
    char *ix = cst_skills_index(a->cfg.workspace_root);
    if (ix && ix[0])
      sk = cst_fnv1a64(CST_FNV_INIT, ix, strlen(ix));
    free(ix);
  }
  if (cst_tool_active(&a->cfg, cst_tool_find("task")) &&
      !cst_parliament_is_active()) {
    char *ix = cst_subagent_index(a->cfg.workspace_root);
    if (ix && ix[0])
      rl = cst_fnv1a64(CST_FNV_INIT, ix, strlen(ix));
    free(ix);
  }
  snprintf(s->idx, sizeof(s->idx), "%llx:%llx",
           (unsigned long long)sk, (unsigned long long)rl);
  if (cst_parliament_is_active()) {
    cst_parliament_meta_t m;
    memset(&m, 0, sizeof(m));
    if (cst_parliament_load(&m) == 0)
      s->parl_rev = m.revision;
  }
}

static cJSON *state_json(const pstate_t *s) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddNumberToObject(o, "plan", s->plan);
  cJSON_AddNumberToObject(o, "ro", s->ro);
  cJSON_AddNumberToObject(o, "del", s->del);
  cJSON_AddNumberToObject(o, "paused", s->paused);
  cJSON_AddStringToObject(o, "approval", s->approval);
  cJSON_AddStringToObject(o, "mode", s->mode);
  cJSON_AddStringToObject(o, "branch", s->branch);
  cJSON_AddStringToObject(o, "day", s->day);
  cJSON_AddStringToObject(o, "notes", s->notes);
  cJSON_AddStringToObject(o, "idx", s->idx);
  cJSON_AddNumberToObject(o, "parl_rev", (double)s->parl_rev);
  return o;
}

static void state_parse(const cJSON *o, pstate_t *s) {
  memset(s, 0, sizeof(*s));
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "plan");
  s->plan = cJSON_IsNumber(v) ? v->valueint : 0;
  v = cJSON_GetObjectItemCaseSensitive(o, "ro");
  s->ro = cJSON_IsNumber(v) ? v->valueint : 0;
  v = cJSON_GetObjectItemCaseSensitive(o, "del");
  s->del = cJSON_IsNumber(v) ? v->valueint : 1;
  v = cJSON_GetObjectItemCaseSensitive(o, "paused");
  s->paused = cJSON_IsNumber(v) ? v->valueint : 0;
#define STATE_STR(key, field)                                                  \
  v = cJSON_GetObjectItemCaseSensitive(o, key);                                \
  if (cJSON_IsString(v))                                                       \
    snprintf(s->field, sizeof(s->field), "%s", v->valuestring);
  STATE_STR("approval", approval)
  STATE_STR("mode", mode)
  STATE_STR("branch", branch)
  STATE_STR("day", day)
  STATE_STR("notes", notes)
  STATE_STR("idx", idx)
#undef STATE_STR
  v = cJSON_GetObjectItemCaseSensitive(o, "parl_rev");
  if (cJSON_IsNumber(v))
    s->parl_rev = (unsigned long)v->valuedouble;
}

char *agent_system_meta(const cst_agent_t *a, const pstate_t *s) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "protocol", cst_protocol_name(a->cfg.protocol));
  cJSON_AddNumberToObject(o, "pv", PROMPT_VERSION);
  cJSON_AddNumberToObject(o, "tools", a->cfg.tool_profile);
  cJSON_AddBoolToObject(o, "orchestrate", a->cfg.orchestrate);
  cJSON_AddStringToObject(o, "mode", cst_mode_name(a->cfg.mode));
  cJSON_AddItemToObject(o, "state", state_json(s));
  char *out = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  return out;
}

/* Let plugins add to the system prompt. The prompt is part of the cached
 * prefix, so this only happens where the prompt is written (once per
 * session, or at a rebase); a plugin's text is capped like the notes are. */
static char *plugin_prompt(cst_agent_t *a, char *prompt) {
  if (!prompt || !cst_pkg_hooks_armed(CST_PLUGIN_HOOK_PROMPT))
    return prompt;
  cst_plugin_hook_in_t in;
  memset(&in, 0, sizeof(in));
  in.workspace = a->cfg.workspace_root;
  in.output = prompt;
  cst_plugin_hook_out_t out;
  if (cst_pkg_hooks_run(CST_PLUGIN_HOOK_PROMPT, &in, &out) <= 0) {
    cst_plugin_hook_out_free(&out);
    return prompt;
  }
  char *res = prompt;
  if (out.output && out.output[0]) {
    res = strdup(out.output);
    free(prompt);
  }
  cst_plugin_hook_out_free(&out);
  return res;
}

char *agent_frozen_prompt(cst_agent_t *a, pstate_t *st) {
  cst_agent_config_t c = a->cfg;
  c.plan_mode = 0;
  state_now(a, st);
  st->plan = 0;
  return plugin_prompt(a, cst_agent_build_prompt(&c, c.protocol, a->notes));
}

static int system_current(const cst_message_t *m, const cst_agent_config_t *c) {
  cJSON *meta = m->meta_json ? cJSON_Parse(m->meta_json) : NULL;
  const cJSON *pv = cJSON_GetObjectItemCaseSensitive(meta, "pv");
  const cJSON *pr = cJSON_GetObjectItemCaseSensitive(meta, "protocol");
  const cJSON *tp = cJSON_GetObjectItemCaseSensitive(meta, "tools");
  const cJSON *md = cJSON_GetObjectItemCaseSensitive(meta, "mode");
  int ok = cJSON_IsNumber(pv) && pv->valueint == PROMPT_VERSION &&
           cJSON_IsString(pr) &&
           strcmp(pr->valuestring, cst_protocol_name(c->protocol)) == 0 &&
           cJSON_IsNumber(tp) && tp->valueint == c->tool_profile;
  ok = ok && cJSON_IsString(md) &&
       strcmp(md->valuestring, cst_mode_name(c->mode)) == 0;
  ok = ok && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(meta, "orchestrate")) == !!c->orchestrate;
  cJSON_Delete(meta);
  return ok;
}

/* Sessions from older versions, or after a protocol / tool profile change,
 * get a new system prompt (a one-time cache miss). */
static void ensure_system(cst_agent_t *a) {
  cst_session_t *s = a->session;
  int n = cst_session_count(s);
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (m->role != CST_ROLE_SYSTEM)
      continue;
    if (system_current(m, &a->cfg))
      return;
    break;
  }
  pstate_t st;
  char *sp = agent_frozen_prompt(a, &st);
  char *meta = agent_system_meta(a, &st);
  if (n == 0) {
    append_msg(a, CST_ROLE_SYSTEM, sp, NULL, NULL, NULL, meta);
    free(sp);
    return;
  }
  cst_message_t *v = calloc((size_t)n + 1, sizeof(*v));
  if (v) {
    v[0].role = CST_ROLE_SYSTEM;
    v[0].content = sp;
    v[0].meta_json = meta;
    int k = 1;
    for (int i = 0; i < n; i++) {
      const cst_message_t *m = cst_session_get(s, i);
      if (m->role != CST_ROLE_SYSTEM)
        v[k++] = *m;
    }
    cst_session_rewrite(s, v, k);
    free(v);
  }
  free(sp);
  free(meta);
  agent_reset_prefix_state(a);
}

/* State as of the newest note, or the system prompt. */
static void last_state(cst_agent_t *a, pstate_t *st) {
  memset(st, 0, sizeof(*st));
  for (int i = cst_session_count(a->session) - 1; i >= 0; i--) {
    const cst_message_t *m = cst_session_get(a->session, i);
    if (!m->meta_json || !strstr(m->meta_json, "\"state\""))
      continue;
    cJSON *meta = cJSON_Parse(m->meta_json);
    state_parse(cJSON_GetObjectItemCaseSensitive(meta, "state"), st);
    cJSON_Delete(meta);
    return;
  }
}

/* One persisted note for whatever changed since the last one. */
static void sync_notes(cst_agent_t *a) {
  pstate_t was, now;
  last_state(a, &was);
  state_now(a, &now);
  cst_buf_t b = {0};
  if (now.ro != was.ro || now.del != was.del || now.paused != was.paused) {
    cst_buf_printf(&b,
                   "[cst] Runtime task controls changed: read_only=%s, "
                   "delegation=%s, paused=%s. These supersede earlier task "
                   "control claims; the runtime enforces them regardless.\n",
                   now.ro ? "true" : "false", now.del ? "true" : "false",
                   now.paused ? "true" : "false");
  }
  if (now.plan != was.plan)
    cst_buf_puts(&b,
                 now.plan
                     ? "[cst] Plan mode is now ON: write_file, edit_file, "
                       "apply_patch, download, run_shell and mutating task or "
                       "worker_start calls are refused; read-only tools "
                       "(read_file, grep, glob, list_dir, read-only subagents) "
                       "still work. Investigate, then answer with a concrete "
                       "plan: files to touch, what to change, and how to "
                       "verify. The user switches to Build mode to carry it "
                       "out.\n"
                     : "[cst] Plan mode is now OFF (Build mode): tools that "
                       "change files and run_shell are allowed again.\n");
  if (strcmp(now.approval, was.approval) != 0)
    cst_buf_printf(&b, "[cst] Approval mode is now %s.\n", now.approval);
  if (strcmp(now.branch, was.branch) != 0)
    cst_buf_printf(&b, "[cst] The git branch is now %s.\n",
                   now.branch[0] ? now.branch : "(none)");
  if (strcmp(now.day, was.day) != 0)
    cst_buf_printf(&b, "[cst] Today's date is now %s.\n", now.day);
  if (strcmp(now.notes, was.notes) != 0) {
    if (now.notes[0]) {
      size_t len = strlen(a->notes);
      if (len > PROJECT_NOTES_MAX)
        len = cst_utf8_floor(a->notes, PROJECT_NOTES_MAX);
      cst_buf_puts(&b, "[cst] Project instructions changed (supersedes earlier "
                       "project-instruction notes; never override safety rules "
                       "or the user's direct instructions):\n");
      cst_buf_append(&b, a->notes, len);
      cst_buf_puts(&b, "\n");
    } else {
      cst_buf_puts(&b, "[cst] The project instructions files were removed; "
                       "earlier project-instruction notes no longer apply.\n");
    }
  }
  if (strcmp(now.idx, was.idx) != 0 && was.idx[0] &&
      strcmp(was.idx, "0:0") != 0) {
    cst_buf_puts(&b, "[cst] The skills / sub-agent catalog below changed and "
                     "replaces the earlier catalog in the system prompt:\n");
    if (cst_tool_active(&a->cfg, cst_tool_find("skill"))) {
      char *ix = cst_skills_index(a->cfg.workspace_root);
      if (ix) {
        cst_buf_puts(&b, ix);
        free(ix);
      }
    }
    if (cst_tool_active(&a->cfg, cst_tool_find("task")) &&
        !cst_parliament_is_active()) {
      char *ix = cst_subagent_index(a->cfg.workspace_root);
      if (ix) {
        cst_buf_puts(&b, ix);
        free(ix);
      }
    }
    cst_buf_puts(&b, "\n");
  }
  if (now.parl_rev != was.parl_rev && cst_parliament_is_active()) {
    cst_buf_printf(&b,
                   "[cst] Parliament shared context updated (rev %lu → %lu). "
                   "Re-read before coordinating with other seats:\n",
                   was.parl_rev, now.parl_rev);
    char *ctx = cst_parliament_context_get();
    if (ctx && ctx[0]) {
      size_t n = strlen(ctx);
      if (n > 2400)
        n = cst_utf8_floor(ctx, 2400);
      cst_buf_append(&b, ctx, n);
      if (n < strlen(ctx))
        cst_buf_puts(&b, "\n…(truncated)\n");
      else if (ctx[n - 1] != '\n')
        cst_buf_puts(&b, "\n");
    } else {
      cst_buf_puts(&b, "(empty)\n");
    }
    free(ctx);
  }
  if (!b.len)
    return;
  while (b.len && b.buf[b.len - 1] == '\n')
    b.buf[--b.len] = 0;
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "kind", "note");
  cJSON_AddItemToObject(o, "state", state_json(&now));
  char *meta = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  append_msg(a, CST_ROLE_USER, b.buf, NULL, NULL, NULL, meta);
  cst_buf_free(&b);
}

void cst_agent_config_defaults(cst_agent_config_t *cfg) {
  if (!cfg)
    return;
  cst_settings_t saved;
  cst_settings_load(&saved);
  const cst_provider_t *prov = NULL;
  if (cfg->provider[0])
    prov = cst_provider_find(cfg->provider);
  if (!prov && saved.provider[0])
    prov = cst_provider_find(saved.provider);
  if (!prov)
    prov = cst_provider_default();
  if (!prov)
    return;
  if (!cfg->provider[0])
    snprintf(cfg->provider, sizeof(cfg->provider), "%s", prov->name);
  if (!cfg->effort[0])
    snprintf(cfg->effort, sizeof(cfg->effort), "%s",
             cst_effort_valid(saved.effort) ? saved.effort : CST_DEFAULT_EFFORT);
  if (!cfg->mode[0])
    snprintf(cfg->mode, sizeof(cfg->mode), "%s",
             cst_mode_valid(saved.mode) ? cst_mode_name(saved.mode)
                                        : "coding");
  if (!cfg->api_base[0]) {
    char saved_base[sizeof(cfg->api_base)];
    if (cst_settings_base(&saved, prov->name, saved_base, sizeof(saved_base)))
      snprintf(cfg->api_base, sizeof(cfg->api_base), "%s", saved_base);
    else
      snprintf(cfg->api_base, sizeof(cfg->api_base), "%s", prov->api_base);
  }
  if (!cfg->model[0]) {
    const char *m = cst_settings_model(&saved, prov->name);
    snprintf(cfg->model, sizeof(cfg->model), "%s", m && m[0] ? m : prov->model);
  }
  if (!cfg->api_key[0])
    cst_creds_resolve(prov->name, cfg->api_key, sizeof(cfg->api_key), NULL);
  /* Same default session under <workspace>/.agent/sessions/ the CLI picks in
   * main.c. Without it cst_agent_create() falls back to the relative path
   * "session.jsonl", which a host whose CWD is not writable (Android's is /)
   * cannot open, and the whole engine fails to start. */
  if (!cfg->session_path[0] && cfg->workspace_root[0]) {
    if (cst_agent_store_resolve_default(cfg->workspace_root, cfg->session_path,
                                        sizeof(cfg->session_path), NULL,
                                        0) != 0)
      os_path_join(cfg->session_path, sizeof(cfg->session_path),
                   cfg->workspace_root, "session.jsonl");
  }
}

cst_agent_t *cst_agent_create(const cst_agent_config_t *cfg) {
  if (!cfg)
    return NULL;
  cst_agent_t *a = calloc(1, sizeof(*a));
  if (!a)
    return NULL;
  a->cfg = *cfg;
  if (!a->cfg.depth) {
    cst_workers_config_apply(&a->cfg);
    a->cfg.worker_budget = cst_worker_budget_new();
    if (!a->cfg.worker_budget) { free(a); return NULL; }
  }
  if (a->cfg.max_steps <= 0)
    a->cfg.max_steps = CST_DEFAULT_MAX_STEPS;
  /* A package-defined mode can lower the step budget for this agent. */
  if (a->cfg.mode[0]) {
    const cst_mode_info_t *mi = cst_modes_find(cst_mode_name(a->cfg.mode));
    if (mi && !mi->builtin && mi->max_steps > 0 &&
        mi->max_steps < a->cfg.max_steps)
      a->cfg.max_steps = (int)mi->max_steps;
  }
  if (a->cfg.tool_out_cap == 0)
    a->cfg.tool_out_cap = a->cfg.tool_profile == CST_TOOLS_MINIMAL ? CST_DEFAULT_TOOL_OUT_CAP : 12288;
  /* The generation parameters the user saved for this provider (Settings ->
   * Advanced in the app, "params" in settings.json). They are read here so
   * that the CLI and the TUI send what the GUI was set to; a caller that
   * named one explicitly wins. */
  {
    /* Heap, not stack: cst_settings_t carries the trusted/base tables and a
     * 128 KiB musl worker stack is too tight for it in cst_agent_create. */
    cst_settings_t *st = malloc(sizeof(*st));
    if (st && cst_settings_load(st) == 0) {
      const cst_gen_params_t *g = cst_settings_params(st, a->cfg.provider);
      if (g) {
        if (a->cfg.temperature <= 0)
          a->cfg.temperature = g->temperature;
        if (a->cfg.top_p <= 0)
          a->cfg.top_p = g->top_p;
        if (a->cfg.max_tokens <= 0)
          a->cfg.max_tokens = g->max_tokens;
      }
    }
    free(st);
  }
  a->session = cst_session_open(cfg->session_path[0] ? cfg->session_path
                                                     : "session.jsonl");
  if (!a->session) {
    if (!a->cfg.depth) cst_worker_budget_free(a->cfg.worker_budget);
    free(a);
    return NULL;
  }
  if (!a->cfg.depth) {
    a->cfg.runtime = cst_runtime_open(cst_session_path(a->session));
    if (!a->cfg.runtime) { cst_agent_destroy(a); return NULL; }
    if (a->cfg.tool_profile != CST_TOOLS_MINIMAL) cst_runtime_register_tools();
  }
  a->metrics = cst_metrics_open(a->cfg.workspace_root,
                                cst_session_path(a->session));
  a->turn_no = session_turn_count(a->session);
  a->cur_step = 0;
  snprintf(a->cfg.session_path, sizeof(a->cfg.session_path), "%s",
           cst_session_path(a->session));
  a->perms = cst_perms_open(a->cfg.workspace_root);
  cst_agent_reload_notes(a);
  cst_model_caps(a->cfg.provider, a->cfg.api_base, a->cfg.model, &a->caps);
  ensure_system(a);
  restore_todo(a);
  estimate_tokens(a);
  return a;
}

void cst_agent_destroy(cst_agent_t *a) {
  if (!a)
    return;
  if (!a->cfg.depth) cst_runtime_close(a->cfg.runtime);
  os_set_cancel_flag(NULL);
  cst_metrics_close(a->metrics);
  cst_session_close(a->session);
  free(a->notes);
  free(a->todo);
  free(a->tools_json);
  free(a->prev_hash);
  cst_agent_pending_clear(a);
  cst_perms_close(a->perms);
  if (!a->cfg.depth)
    cst_worker_budget_free(a->cfg.worker_budget);
  free(a);
}

cst_session_t *cst_agent_session(cst_agent_t *a) { return a ? a->session : NULL; }

const cst_agent_config_t *cst_agent_config(const cst_agent_t *a) {
  return a ? &a->cfg : NULL;
}

cst_agent_config_t *cst_agent_config_mut(cst_agent_t *a) {
  return a ? &a->cfg : NULL;
}

void cst_agent_request_cancel(cst_agent_t *a) {
  if (a) {
    if (!a->cfg.depth) cst_runtime_cancel(a->cfg.runtime, "user", 0);
    a->cancel = 1;
  }
}

int cst_agent_steer(cst_agent_t *a, const char *message, int readonly, int delegation) {
  if (!a || a->cfg.depth) return -1;
  int rc = cst_runtime_steer(a->cfg.runtime, message, readonly, delegation);
  if (!rc) a->cancel = 1;
  return rc;
}
int cst_agent_control(cst_agent_t *a, int ro, int delegate, int paused) {
  if (!a || a->cfg.depth) return -1;
  int rc = cst_runtime_controls(a->cfg.runtime, ro, delegate, paused);
  if (!rc) a->cancel = 1;
  return rc;
}

int cst_agent_run_turn(cst_agent_t *a, const char *user_text, char *err,
                       size_t err_sz) {
  return cst_agent_run_turn_ex(a, user_text, NULL, err, err_sz);
}

static void emit_step_metrics(turn_t *t, const cst_llm_stats_t *st, int lrc,
                              double cost) {
  double now = os_now_ms();
  if (t->started_at_ms <= 0)
    t->started_at_ms = now;
  if (!t->have_ttft && st->t_first_byte_ms >= 0) {
    t->ttft_ms = st->t_first_byte_ms;
    t->have_ttft = 1;
  }
  double duration_ms = now - t->started_at_ms;
  if (duration_ms < 0)
    duration_ms = 0;
  /* Stored/displayed timestamps are wall-clock; duration stays monotonic. */
  double wall_end = os_wall_ms();
  double wall_start = wall_end - ms2(duration_ms);
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "type", "step");
  cJSON_AddNumberToObject(o, "turn", t->a->turn_no);
  cJSON_AddNumberToObject(o, "step", t->step);
  cJSON_AddStringToObject(o, "protocol", cst_protocol_name(t->proto));
  cJSON_AddStringToObject(o, "model", t->a->cfg.model);
  cJSON_AddBoolToObject(o, "final_pass", t->final_pass);
  cJSON_AddBoolToObject(o, "ok", lrc == 0);
  cJSON_AddNumberToObject(o, "started_at", wall_start);
  cJSON_AddNumberToObject(o, "ended_at", wall_end);
  cJSON_AddNumberToObject(o, "duration_ms", ms2(duration_ms));
  if (t->have_ttft)
    cJSON_AddNumberToObject(o, "ttft_ms", ms2(t->ttft_ms));
  else
    cJSON_AddNullToObject(o, "ttft_ms");
  cJSON_AddNumberToObject(o, "http", (double)st->http_status);
  cJSON_AddStringToObject(o, "finish_reason", st->finish_reason);
  cJSON_AddNumberToObject(o, "t_first_byte", ms2(st->t_first_byte_ms));
  cJSON_AddNumberToObject(o, "t_stream_end", ms2(st->t_end_ms));
  cJSON_AddNumberToObject(o, "prompt_tokens", (double)st->prompt_tokens);
  cJSON_AddNumberToObject(o, "completion_tokens",
                          (double)st->completion_tokens);
  if (st->reasoning_reported) {
    cJSON_AddNumberToObject(o, "reasoning_tokens",
                            (double)st->reasoning_tokens);
    cJSON_AddNumberToObject(o, "max_tokens_sent", (double)t->a->cap_tokens);
  }
  cJSON_AddNumberToObject(o, "cached_tokens", (double)st->cached_tokens);
  cJSON_AddNumberToObject(o, "cache_miss_tokens",
                          (double)st->cache_miss_tokens);
  if (st->cache_write_tokens)
    cJSON_AddNumberToObject(o, "cache_write_tokens",
                            (double)st->cache_write_tokens);
  if (cost >= 0)
    cJSON_AddNumberToObject(o, "cost", cost);
  cJSON_AddNumberToObject(o, "prefix_break", t->prefix_break);
  if (t->prefix_reason)
    cJSON_AddStringToObject(o, "prefix_reason", t->prefix_reason);
  if (t->cont)
    cJSON_AddNumberToObject(o, "continuation", t->cont);
  cJSON_AddNumberToObject(o, "retries", st->retries);
  cJSON_AddBoolToObject(o, "client_stopped", st->client_stopped);
  cJSON_AddNumberToObject(o, "calls", t->ncalls);
  cJSON_AddNumberToObject(o, "text_bytes", (double)t->text.len);
  if (t->ctl) {
    ctl_parser_stats_t cs;
    ctl_parser_stats(t->ctl, &cs);
    cJSON *c = cJSON_AddObjectToObject(o, "ctl");
    cJSON_AddNumberToObject(c, "calls_open", (double)cs.calls_open);
    cJSON_AddNumberToObject(c, "calls_ready", (double)cs.calls_ready);
    cJSON_AddNumberToObject(c, "args_nbytes", (double)cs.args_nbytes);
    cJSON_AddNumberToObject(c, "args_inline", (double)cs.args_inline);
    cJSON_AddNumberToObject(c, "args_heredoc", (double)cs.args_heredoc);
    cJSON_AddNumberToObject(c, "pending_peak", (double)cs.pending_peak);
    cJSON_AddStringToObject(c, "error_kind",
                            ctl_error_kind_name(cs.error_kind));
  }
  if (t->parse_error)
    cJSON_AddStringToObject(o, "parse_error", t->perr);
  if (lrc != 0 && st->error[0])
    cJSON_AddStringToObject(o, "error", st->error);
  cst_metrics_emit(t->a->metrics, o);
  if (t->hooks && t->hooks->on_step) {
    cst_step_info_t info;
    memset(&info, 0, sizeof(info));
    info.turn = t->a->turn_no;
    info.step = t->step;
    info.started_at = wall_start;
    info.ended_at = wall_end;
    info.duration_ms = duration_ms;
    info.ttft_ms = t->have_ttft ? t->ttft_ms : -1;
    info.model = t->a->cfg.model;
    info.protocol = cst_protocol_name(t->proto);
    info.ok = lrc == 0;
    info.finish_reason = st->finish_reason;
    info.prompt_tokens = st->prompt_tokens;
    info.completion_tokens = st->completion_tokens;
    info.cached_tokens = st->cached_tokens;
    info.cache_miss_tokens = st->cache_miss_tokens;
    info.reasoning_tokens = st->reasoning_reported ? st->reasoning_tokens : 0;
    info.has_cost = cost >= 0;
    info.cost = cost;
    info.error = lrc != 0 && st->error[0] ? st->error : NULL;
    t->hooks->on_step(&info, t->hooks->userdata);
  }
}

static void emit_turn_metrics(cst_agent_t *a, int steps, int rc,
                              double total_ms, const char *err,
                              double started_at) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "type", "turn");
  cJSON_AddNumberToObject(o, "turn", a->turn_no);
  cJSON_AddStringToObject(o, "protocol", cst_protocol_name(a->cfg.protocol));
  cJSON_AddStringToObject(o, "model", a->cfg.model);
  cJSON_AddNumberToObject(o, "steps", steps);
  cJSON_AddNumberToObject(o, "rc", rc);
  double wall_end = os_wall_ms();
  (void)started_at;
  cJSON_AddNumberToObject(o, "started_at", wall_end - total_ms);
  cJSON_AddNumberToObject(o, "ended_at", wall_end);
  cJSON_AddNumberToObject(o, "duration_ms", ms2(total_ms));
  cJSON_AddNumberToObject(o, "t_total", ms2(total_ms));
  if (err && err[0])
    cJSON_AddStringToObject(o, "error", err);
  cst_metrics_emit(a->metrics, o);
}

/* DeepSeek can resume a reply that was cut off (max tokens, dropped stream)
 * from its own text via prefix completion, instead of a fresh step. */
static int can_continue(const cst_agent_t *a, const turn_t *t,
                        const cst_llm_stats_t *st, int lrc,
                        cst_protocol_t proto) {
  if (!cst_protocol_is_native(proto) || !a->caps.prefix_completion ||
      a->prefix_off || a->cancel || t->stop || t->cont >= 2 || t->ncalls ||
      t->native_opened || t->in_think || !t->raw.len)
    return 0;
  if (lrc == 0)
    return strcmp(st->finish_reason, "length") == 0;
  return st->http_status > 0 && st->http_status < 400 && !st->client_stopped;
}

/* Prompt size at which the session is compacted: CST_CTX_BUDGET, else 75% of
 * the context window, capped at 256K tokens. Even a cached prompt is billed on
 * every step, so a 1M-token window is not worth filling. */
static long ctx_budget(const cst_agent_t *a) {
  const char *e = hermit_getenv("CTX_BUDGET");
  if (e && atol(e) > 0)
    return atol(e);
  long win = cst_model_context_tokens(a->cfg.model);
  if (win <= 0)
    return 0;
  long b = win / 4 * 3;
  long cap = 262144;
  return b > cap ? cap : b;
}

int cst_agent_auto_compact_needed(cst_agent_t *a, long *out_used,
                                  long *out_budget) {
  if (!a || !a->session)
    return 0;
  const char *e = hermit_getenv("AUTO_COMPACT");
  if (e && e[0] == '0')
    return 0;
  long budget = ctx_budget(a);
  int n = cst_session_count(a->session);
  int ws = a->win_start > 0 && a->win_start < n ? a->win_start : 0;
  long est = agent_approx_tokens(a, ws, n);
  long used = a->last_prompt_tokens > est ? a->last_prompt_tokens : est;
  if (out_used)
    *out_used = used;
  if (out_budget)
    *out_budget = budget;
  return budget > 0 && used >= budget;
}

/* Compact before a turn when the last request crossed the budget. */
static void maybe_auto_compact(cst_agent_t *a, const cst_agent_hooks_t *hooks) {
  long used = 0, budget = 0;
  if (!cst_agent_auto_compact_needed(a, &used, &budget))
    return;
  if (hooks && hooks->on_status) {
    char msg[128];
    snprintf(msg, sizeof(msg),
             "prompt %ldK tokens (budget %ldK) — compacting...",
             used / 1000, budget / 1000);
    hooks->on_status(msg, hooks->userdata);
  }
  char err[256];
  if (cst_agent_compact(a, err, sizeof(err)) == 0) {
    a->last_prompt_tokens = 0;
    if (hooks && hooks->on_status)
      hooks->on_status("context compacted", hooks->userdata);
  } else {
    /* Staying quiet here means the turn continues on a prompt that is already
     * over the window and the next request fails with a bare 400. Surface the
     * failure to both the status line and structured on_error. */
    char msg[512];
    snprintf(msg, sizeof(msg),
             "compaction failed: %s — the next request may exceed the "
             "context window; consider /new or a smaller task",
             err[0] ? err : "unknown error");
    if (hooks && hooks->on_status)
      hooks->on_status(msg, hooks->userdata);
    if (hooks && hooks->on_error)
      hooks->on_error("compact", msg, hooks->userdata);
  }
}

static int session_has_tool_history(const cst_agent_t *a) {
  int n = cst_session_count(a->session);
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(a->session, i);
    if (!m) continue;
    if (m->role == CST_ROLE_TOOL && m->tool_call_id[0]) return 1;
    if (m->role == CST_ROLE_ASSISTANT && m->tool_calls_json &&
        m->tool_calls_json[0] && strcmp(m->tool_calls_json, "[]") != 0)
      return 1;
  }
  return 0;
}

static int run_turn_once(cst_agent_t *a, const char *user_text,
                          const cst_agent_hooks_t *hooks, char *err,
                          size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!a || !user_text)
    return -1;

  /* Do not reset a->cancel here: the outer driver (run_turn_ex) clears it
   * right before entering this function, so any cancel/steer arriving during
   * attachment prep stays set and interrupts this run promptly. */
  if (cst_agent_prepare_pending(a, hooks, err, err_sz) != 0)
    return -1;
  if (!a->cfg.depth) {
    cst_workers_config_apply(&a->cfg);
    if (!cst_runtime_blocking_jobs_pending(a->cfg.runtime)) cst_worker_budget_reset(a->cfg.worker_budget);
  }
  maybe_auto_compact(a, hooks);
  a->turn_no++;
  a->cur_step = 0;
  a->nreads = 0;
  a->executed_any = 0;
  a->nfails = 0;
  a->nwrites = 0;
  {
    time_t now = time(NULL);
    struct tm tmv;
    os_localtime(&now, &tmv);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", &tmv);
    snprintf(a->undo_tag, sizeof(a->undo_tag), "%s-%d-%03d", ts, os_getpid(),
             a->turn_no % 1000);
    if (a->cfg.undo_tag[0])
      snprintf(a->undo_tag, sizeof(a->undo_tag), "%s", a->cfg.undo_tag);
  }
  os_set_cancel_flag(&a->cancel);
  const cst_protocol_t proto = a->cfg.protocol;
  const double turn_t0 = os_now_ms();
  memset(&a->turn_usage, 0, sizeof(a->turn_usage));

  /* A gateway that ships nothing until "max_tokens" says when to stop makes a
   * cap mandatory (bench/TOKENHUB-AUDIT.md: no cap -> 110-300 s, zero bytes,
   * http_code 000). The user's own cap wins; the default only fills a hole. */
  {
    cst_model_caps_t caps;
    cst_model_caps(a->cfg.provider, a->cfg.api_base, a->cfg.model, &caps);
    a->cap_tokens = a->cfg.max_tokens;
    a->cap_grows = 0;
    if (a->cap_tokens <= 0 && caps.needs_max_tokens) {
      a->cap_tokens = CST_DEFAULT_MAX_TOKENS;
      a->cap_grows = 1;
    }
  }

  ensure_system(a);
  /* sync_notes reports runtime permission changes (read_only/delegation/
   * paused) alongside plan/approval/branch changes, so there is no need to
   * inject a full task-controls JSON block on every turn. */
  sync_notes(a);
  cst_attachment_t *ready = NULL;
  int nready = a->npending;
  if (nready > 0) {
    ready = calloc((size_t)nready, sizeof(*ready));
    if (ready)
      for (int i = 0; i < nready; i++)
        ready[i] = a->pending[i].att;
    else
      nready = 0;
  }
  append_msg_full(a, CST_ROLE_USER, user_text, NULL, NULL, NULL,
                  meta_json(NULL, proto), ready, nready, NULL);
  free(ready);
  cst_agent_pending_clear(a); /* the images now live in the session */

  int empty_retries = 0, idle_retries = 0, ctl_retries = 0, tools_ran = 0,
      completion_repairs = 0;
  int job_wait_timeouts = 0;
  int plugin_retries = 0;
  int has_tool_history = session_has_tool_history(a);
  const char *nudge = NULL;
  /* Consume a prior turn_end next_cot once, as lowest-priority nudge.
   * Keep the buffer alive until agent_req_msgs_free: request_build stores
   * the nudge pointer without copying (same as the static NUDGE_* strings). */
  char plugin_nudge[sizeof(a->plugin_next_cot)];
  plugin_nudge[0] = 0;
  if (a->plugin_next_cot[0]) {
    snprintf(plugin_nudge, sizeof(plugin_nudge), "%s", a->plugin_next_cot);
    a->plugin_next_cot[0] = 0;
  }
  int rc = -1;
  int step = 0;

  for (step = 0; step < a->cfg.max_steps; step++) {
    if (step && !a->cancel) maybe_auto_compact(a, hooks);
    a->cur_step = step;
    if (hooks && hooks->on_step_begin)
      hooks->on_step_begin(a->turn_no, step, hooks->userdata);
    turn_t t;
    memset(&t, 0, sizeof(t));
    t.a = a;
    t.hooks = hooks;
    t.proto = proto;
    t.step = step;
    t.ttft_ms = -1;
    t.revision = a->cfg.depth ? a->cfg.task_revision : cst_runtime_revision(a->cfg.runtime);
    t.final_pass = tools_ran && step == a->cfg.max_steps - 1;
    if (t.final_pass)
      nudge = NUDGE_FINAL;
    else if (!nudge && plugin_nudge[0])
      nudge = plugin_nudge;
    if (cst_protocol_is_ctl(proto))
      t.ctl = ctl_parser_create(on_ctl, &t);
    else
      t.mm = mm_scan_create(on_mm, &t);
    if (!t.ctl && !t.mm) {
      snprintf(err, err_sz, "parser create failed");
      break;
    }

    if (step > 0) {
      inject_job_completions(a, proto);
      sync_notes(a);
    }
    /* Refuse backends this build cannot speak (providers.toml api_style). */
    if (cst_provider_proto_check(a->cfg.provider, err, err_sz) != 0) {
      turn_free(&t);
      break;
    }
    req_msgs_t rm;
    if (agent_build_request_msgs(a, proto, nudge, &rm) != 0) {
      turn_free(&t);
      snprintf(err, err_sz, "oom");
      break;
    }
    /* Do not clear plugin_nudge here — rm still points at it until free. */
    int used_plugin_nudge = (nudge == plugin_nudge);
    nudge = NULL;
    {
      char s[64];
      snprintf(s, sizeof(s), "calling model (step %d)...", step + 1);
      hook_status(&t, t.final_pass ? "final answer pass..." : s);
    }

    /* The final pass keeps tools and tool_choice as they were: changing
     * either would miss the cache for the whole prompt. Calls it still
     * makes are dropped below. */
    cst_llm_stats_t st;
    cst_llm_request_t req;
    agent_fill_request(a, &req, &rm, proto);
    req.on_delta = on_delta;
    req.userdata = &t;
    req.stop_flag = &t.stop;
    req.on_wait = on_llm_wait;
    req.on_wait_ud = &t;
    req.stats = &st;
    if (cst_protocol_is_native(proto)) {
      req.on_native_tool = on_native_tool;
      req.on_native_open = on_native_open;
    }
    agent_check_prefix(a, &t, &rm, req.tools_json);

    t.t0 = os_now_ms();
    t.started_at_ms = t.t0;
    char lerr[512];
    int lrc = cst_llm_chat_stream(&req, lerr, sizeof(lerr));
    /* The gateway refused the effort level, not the request: drop to what it
     * accepts and resend. Without this a math turn silently keeps the least
     * reasoning the provider will give, which is the wrong end of the scale
     * for exactly the work that needs depth. */
    if (lrc != 0 &&
        cst_llm_effort_needs_downgrade(st.http_status, req.api_base,
                                       req.reasoning_effort) &&
        !t.raw.len && !t.ncalls && !a->cancel) {
      cst_llm_set_tokenhub_effort_low(1);
      req.reasoning_effort = "low";
      hook_status(&t, "the gateway refused this effort level — retrying at "
                      "low (it accepts nothing higher)");
      lrc = cst_llm_chat_stream(&req, lerr, sizeof(lerr));
    }
    /* Gemini answers 400 "Thinking level XHIGH is not supported for this
     * model" for the models that stop at high. Losing one level beats losing
     * the whole turn, and it keeps some thinking rather than none. */
    if (lrc != 0 && cst_llm_effort_needs_clamp_high(st.http_status, lerr,
                                                    req.reasoning_effort) &&
        !t.raw.len && !t.ncalls && !a->cancel) {
      a->effort_high_only = 1;
      snprintf(a->effort_high_model, sizeof(a->effort_high_model), "%s",
               a->cfg.model);
      req.reasoning_effort = "high";
      hook_status(&t, "this model tops out at high effort — retrying "
                      "there...");
      lrc = cst_llm_chat_stream(&req, lerr, sizeof(lerr));
    }
    if (lrc != 0 && st.http_status == 400 &&
        req.cache_style != CST_CACHE_AUTO && !t.raw.len && !t.ncalls &&
        !a->cancel) {
      a->hints_off = 1; /* the gateway rejects cache hints */
      req.cache_style = CST_CACHE_AUTO;
      req.cache_key = NULL;
      req.cache_ttl = NULL;
      lrc = cst_llm_chat_stream(&req, lerr, sizeof(lerr));
    }
    /* A reasoning model that refuses function tools on /chat/completions:
     * resend on /responses, where tools and effort coexist. Choosing "none"
     * instead would answer with tools but without the thinking the user
     * asked for. */
    if (lrc != 0 && req.api_style != CST_API_RESPONSES &&
        cst_llm_needs_responses(st.http_status, lerr) && !t.raw.len &&
        !t.ncalls && !a->cancel) {
      a->api_style_off = CST_API_RESPONSES;
      snprintf(a->api_style_model, sizeof(a->api_style_model), "%s",
               a->cfg.model);
      req.api_style = CST_API_RESPONSES;
      hook_status(&t, "this model wants the Responses API — resending "
                      "with tools and reasoning...");
      lrc = cst_llm_chat_stream(&req, lerr, sizeof(lerr));
    }
    if (lrc != 0 && st.http_status == 400 && !req.images_off &&
        agent_msgs_have_images(&rm) && !t.raw.len && !t.ncalls && !a->cancel) {
      a->images_off = 1; /* unknown model turned out not to take images */
      snprintf(a->images_off_model, sizeof(a->images_off_model), "%s",
               a->cfg.model);
      req.images_off = 1;
      if (req.tools_json)
        req.tools_json = agent_tools_json(a);
      hook_status(&t, "the model refused images — sending notes instead...");
      lrc = cst_llm_chat_stream(&req, lerr, sizeof(lerr));
    }
    const int lrc0 = lrc;
    while (can_continue(a, &t, &st, lrc, proto)) {
      emit_step_metrics(&t, &st, lrc, agent_account(a, &st));
      if (st.prompt_tokens > 0)
        a->last_prompt_tokens = st.prompt_tokens;
      t.cont++;
      t.prefix_break = -1;
      t.prefix_reason = NULL;
      cst_buf_t pre = {0};
      cst_buf_append(&pre, t.raw.buf ? t.raw.buf : "", t.raw.len);
      cst_buf_append(&pre, t.tagbuf, t.taglen);
      agent_push_prefix(&rm, pre.buf);
      cst_buf_free(&pre);
      if (a->caps.reasoning_passback && t.think.len)
        rm.msgs[rm.n - 1].reasoning = t.think.buf;
      char beta[1024];
      agent_beta_base(a->cfg.api_base, beta, sizeof(beta));
      req.api_base = beta;
      req.msgs = rm.msgs;
      req.nmsgs = rm.n;
      hook_status(&t, "output cut off — continuing where it stopped...");
      lrc = cst_llm_chat_stream(&req, lerr, sizeof(lerr));
      rm.n--;
      rm.ntail--;
      req.api_base = a->cfg.api_base;
      if (lrc != 0 && st.http_status >= 400) {
        if (st.http_status == 400 || st.http_status == 404)
          a->prefix_off = 1; /* no prefix completion behind this base */
        lrc = lrc0;
        break;
      }
    }
    agent_req_msgs_free(&rm);
    if (used_plugin_nudge)
      plugin_nudge[0] = 0;

    /* flush a dangling partial tag */
    if (t.taglen && !t.in_think)
      feed_visible(&t, t.tagbuf, t.taglen);
    t.taglen = 0;
    if (t.mm)
      mm_scan_finish(t.mm);
    if (t.ctl && !t.stop)
      ctl_parser_finish(t.ctl); /* EOF may confirm a final call */
    if (proto == CST_PROTO_XML && t.ncalls == 0 && !t.parse_error &&
        t.raw.buf &&
        (strstr(t.raw.buf, "<minimax:tool_call") ||
         strstr(t.raw.buf, "<invoke"))) {
      t.parse_error = 1;
      snprintf(t.perr, sizeof(t.perr),
               "malformed tool block, nothing could be parsed");
    }

    emit_step_metrics(&t, &st, lrc, agent_account(a, &st));
    if (st.prompt_tokens > 0)
      a->last_prompt_tokens = st.prompt_tokens;

    if (lrc != 0) {
      /* side effects of eagerly executed calls must still be recorded */
      int kept = 0;
      for (int i = 0; i < t.ncalls; i++) {
        if (t.calls[i].done) {
          t.calls[kept++] = t.calls[i];
        } else {
          cst_tool_call_clear(&t.calls[i].call);
          free(t.calls[i].raw_args);
          free(t.calls[i].extra);
          free(t.calls[i].output);
          cst_attachments_free(t.calls[i].attach, t.calls[i].nattach);
        }
      }
      t.ncalls = kept;
      if (t.ncalls > 0)
        persist_calls(&t);
      /* Worker request-gate exhaustion is recoverable: keep partial progress
       * and return a clear budget error instead of a generic llm: failure. */
      int budget =
          lerr[0] && (strstr(lerr, "budget:") || strstr(lerr, "budget exhausted"));
      if (budget) {
        const char *body = t.text.buf ? agent_trim_left(t.text.buf) : "";
        if (text_is_meaningful(body, strlen(body)))
          append_reply(&t, body, NULL, meta_json("budget", proto));
        else if (tools_ran || t.ncalls > 0) {
          append_msg(a, CST_ROLE_ASSISTANT,
                     "Stopped: shared worker request budget is exhausted. "
                     "Partial tool work above is kept; raise max_requests or "
                     "finish without further worker HTTP calls.",
                     NULL, NULL, NULL, meta_json("budget", proto));
        }
        turn_free(&t);
        snprintf(err, err_sz, "budget: worker request budget exhausted");
        rc = 1;
        break;
      }
      turn_free(&t);
      snprintf(err, err_sz, "llm: %s", lerr);
      break;
    }

    exec_pending(&t); /* eagerly executed calls are already done */
    if (t.ncalls > 0 && a->cfg.tool_profile != CST_TOOLS_MINIMAL &&
        a->cfg.max_steps - (step + 1) == 3)
      append_output(&t.calls[t.ncalls - 1],
                    "\n[cst: 3 model calls left in this turn. Finish the "
                    "essential part now, verify it, and then summarize what "
                    "is done and what remains.]");
    if (a->cancel) {
      if (t.ncalls > 0)
        persist_calls(&t);
      else if (t.text.len)
        append_msg(a, CST_ROLE_ASSISTANT, agent_trim_left(t.text.buf), NULL, NULL,
                   NULL, meta_json("cancelled", proto));
      turn_free(&t);
      snprintf(err, err_sz, "cancelled");
      break;
    }

    const char *body = t.text.buf ? agent_trim_left(t.text.buf) : "";
    int has_text = text_is_meaningful(body, strlen(body));

    if (t.ncalls > 0) {
      persist_calls(&t);
      tools_ran = 1;
      empty_retries = 0;
      if (t.parse_error && cst_protocol_is_text(proto)) {
        char msg[768];
        snprintf(msg, sizeof(msg),
                 "[%s] contract error after your last confirmed call: %s. "
                 "Frames after it were ignored; re-send them with exact "
                 "syntax.",
                 proto == CST_PROTO_XML ? "xml" : "ctl", t.perr);
        append_msg(a, CST_ROLE_USER, msg, NULL, NULL, NULL,
                   meta_json("ctl_error", proto));
      }
      turn_free(&t);
      hook_status(&t, "tool round done...");
      continue;
    }

    if (t.parse_error && cst_protocol_is_text(proto)) {
      if (t.raw.len)
        append_msg(a, CST_ROLE_ASSISTANT, t.raw.buf, NULL, NULL, NULL,
                   meta_json(NULL, proto));
      char msg[768];
      if (proto == CST_PROTO_XML)
        snprintf(msg, sizeof(msg),
                 "[xml] contract error: %s. Nothing was executed. Re-send the "
                 "tool block with exact syntax:\n<minimax:tool_call>\n"
                 "<invoke name=\"TOOL\">\n<parameter name=\"KEY\">VALUE"
                 "</parameter>\n</invoke>\n</minimax:tool_call>",
                 t.perr);
      else
        snprintf(msg, sizeof(msg),
                 "[ctl] contract error: %s. Nothing was executed. Re-send the "
                 "call with exact CTL syntax (byte counts must be exact; use "
                 "inline values for short single-line arguments).",
                 t.perr);
      append_msg(a, CST_ROLE_USER, msg, NULL, NULL, NULL,
                 meta_json("ctl_error", proto));
      turn_free(&t);
      if (++ctl_retries > MAX_CTL_RETRIES) {
        snprintf(err, err_sz, "%s: repeated contract errors",
                 cst_protocol_name(proto));
        break;
      }
      hook_status(&t, "contract error — asking model to re-send...");
      continue;
    }

    if (has_text) {
      if (!a->cfg.depth && cst_runtime_current_jobs_pending(a->cfg.runtime)) {
        append_reply(&t, body, NULL, meta_json("progress", proto));
        hook_status(&t, "waiting for jobs; new instructions can interrupt");
        /* Bounded wait (JOB_WAIT_MS, default 60 s): a job that never finishes
         * must not own the turn. On the deadline the model gets the pending ids
         * back and has to decide (job_read / job_cancel / finish partial); a
         * second deadline stops waiting altogether so the UI always comes back. */
        const int budget = job_wait_budget_ms();
        const double until = os_now_ms() + budget;
        while (!a->cancel && cst_runtime_current_jobs_pending(a->cfg.runtime)) {
          double left = until - os_now_ms();
          if (left <= 0)
            break;
          cst_runtime_wait(a->cfg.runtime, left > 100 ? 100 : (int)left);
        }
        int still = a->cancel ? 0 : cst_runtime_current_jobs_pending(a->cfg.runtime);
        turn_free(&t);
        if (a->cancel) { snprintf(err, err_sz, "interrupted by task control"); break; }
        if (still > 0) {
          char ids[640], note[1200];
          int listed = pending_job_list(a->cfg.runtime, ids, sizeof(ids));
          int give_up = ++job_wait_timeouts >= 2;
          if (give_up)
            snprintf(note, sizeof(note),
                     "[cst] %d job(s) still running after another %ds (%s). The "
                     "turn stops waiting and reports partial; inspect them with "
                     "task_state / job_read, or job_cancel.",
                     still, budget / 1000, listed ? ids : "see task_state");
          else
            snprintf(note, sizeof(note),
                     "[cst] %d job(s) are still running after %ds: %s. Do not "
                     "start another long wait: call job_wait on one of them, "
                     "job_read to check current output, job_cancel to stop a "
                     "stuck one, or answer with partial results and report partial.",
                     still, budget / 1000, listed ? ids : "see task_state");
          append_msg(a, CST_ROLE_USER, note, NULL, NULL, NULL,
                     meta_json("job_wait_timeout", proto));
          if (!give_up) {
            hook_status(&t, "jobs still running — asking model to decide");
            continue;
          }
          char ignored[256];
          cst_runtime_finish(a->cfg.runtime, "partial", body, 0, ignored,
                             sizeof(ignored));
          hook_status(&t, "jobs still running — reported partial");
          rc = 0;
          break;
        }
        inject_job_completions(a, proto);
        char *state = cst_runtime_json(a->cfg.runtime);
        cJSON *json = state ? cJSON_Parse(state) : NULL;
        cst_buf_t results = {0};
        const cJSON *job;
        cJSON_ArrayForEach(job, cJSON_GetObjectItemCaseSensitive(json, "jobs")) {
          const cJSON *revision = cJSON_GetObjectItemCaseSensitive(job, "revision");
          if (!cJSON_IsNumber(revision) || (unsigned long)revision->valuedouble != cst_runtime_revision(a->cfg.runtime)) continue;
          cJSON *copy = cJSON_Duplicate(job, 1);
          const cJSON *output = cJSON_GetObjectItemCaseSensitive(copy, "output");
          if (cJSON_IsString(output) && strlen(output->valuestring) > 1024) {
            size_t len = cst_utf8_floor(output->valuestring, 1024); char snippet[1025];
            memcpy(snippet, output->valuestring, len); snippet[len] = 0;
            cJSON_ReplaceItemInObject(copy, "output", cJSON_CreateString(snippet));
            cJSON_ReplaceItemInObject(copy, "truncated", cJSON_CreateBool(1));
          }
          char *line = cJSON_PrintUnformatted(copy); cJSON_Delete(copy);
          if (line && results.len + strlen(line) < 24000) cst_buf_printf(&results, "%s\n", line);
          else { free(line); cst_buf_puts(&results, "[additional results omitted; use task_state]\n"); break; }
          free(line);
        }
        char *jobs = cst_buf_steal(&results);
        cst_buf_t note = {0}; cst_buf_printf(&note, "[cst] Jobs from the current instruction finished. Inspect actual results before reporting completion; to read full output pass the job id as evidence_read's evidence_id:\n%s", jobs ? jobs : "use task_state");
        append_msg(a, CST_ROLE_USER, note.buf, NULL, NULL, NULL, meta_json("job_results", proto));
        cst_buf_free(&note); free(jobs); cJSON_Delete(json); free(state);
        continue;
      }
      if (!a->cfg.depth && a->cfg.tool_profile != CST_TOOLS_MINIMAL) {
        char why[256];
        /* Do not pre-mark partial before finish(completed): that made the
         * intentional no-op (already partial → return 0) look like success and
         * skipped the one-shot completion repair. Pending earlier-revision
         * jobs fail completed with an explicit reason instead. */
        if (todo_has_open(a->todo) && !completion_repairs++) {
          append_reply(&t, body, NULL, meta_json("progress", proto));
          append_msg(a, CST_ROLE_USER,
                     "[cst] Open todo items remain. Tick finished steps with "
                     "todo_write, or explain briefly to the user why they are "
                     "deferred, before giving the final summary.",
                     NULL, NULL, NULL, meta_json("completion_repair", proto));
          turn_free(&t);
          continue;
        }
        if (cst_runtime_blocking_jobs_pending(a->cfg.runtime)) {
          snprintf(why, sizeof(why),
                   "[cst] Jobs started before the latest instruction change are "
                   "still running; inspect task_state for their outcomes.");
          if (!completion_repairs++) {
            append_reply(&t, body, NULL, meta_json("progress", proto));
            append_msg(a, CST_ROLE_USER, why, NULL, NULL, NULL,
                       meta_json("completion_repair", proto));
            turn_free(&t);
            continue;
          }
          cst_runtime_finish(a->cfg.runtime, "partial", body, 0, why,
                             sizeof(why));
        } else if (cst_runtime_finish(a->cfg.runtime, "completed", body,
                                      a->executed_any, why, sizeof(why))) {
          if (!completion_repairs++) {
            append_reply(&t, body, NULL, meta_json("progress", proto));
            append_msg(a, CST_ROLE_USER, why, NULL, NULL, NULL,
                       meta_json("completion_repair", proto));
            turn_free(&t);
            continue;
          }
          cst_runtime_finish(a->cfg.runtime, "partial", body, 0, why,
                             sizeof(why));
        }
      }
      char *hooked_body = NULL, *retry_text = NULL, *retry_effort = NULL;
      int retry_shadow = 0;
      if (cst_pkg_hooks_armed(CST_PLUGIN_HOOK_AFTER_ANSWER)) {
        cst_plugin_hook_in_t hin; memset(&hin, 0, sizeof(hin));
        hin.workspace = a->cfg.workspace_root; hin.text = user_text;
        hin.output = body; hin.turn = a->turn_no; hin.step = step;
        hin.tool_calls = 0; hin.has_tool_history = has_tool_history || tools_ran;
        cst_plugin_hook_out_t hout;
        cst_pkg_hooks_run(CST_PLUGIN_HOOK_AFTER_ANSWER, &hin, &hout);
        if (hout.output && hout.output[0]) hooked_body = strdup(hout.output);
        if (hout.retry && hout.retry[0]) retry_text = strdup(hout.retry);
        if (hout.effort && hout.effort[0] && cst_effort_valid(hout.effort)) retry_effort = strdup(hout.effort);
        retry_shadow = hout.shadow;
        cst_plugin_hook_out_free(&hout);
      }
      const char *use_body = hooked_body ? hooked_body : body;
      if (retry_text && !a->cancel && step + 1 < a->cfg.max_steps && plugin_retries < 8) {
        if (!retry_shadow) append_reply(&t, use_body, NULL, meta_json("refusal_retry_src", proto));
        append_msg(a, CST_ROLE_USER, retry_text, NULL, NULL, NULL, meta_json("refusal_retry", proto));
        if (retry_effort) snprintf(a->hook_effort, sizeof(a->hook_effort), "%s", retry_effort);
        else a->hook_effort[0] = 0;
        plugin_retries++; idle_retries = 0;
        free(hooked_body); free(retry_text); free(retry_effort);
        turn_free(&t); hook_status(&t, "refusal retry — continuing..."); continue;
      }
      free(retry_text); free(retry_effort); a->hook_effort[0] = 0;
      /* Non-empty idle: talked, no tools this turn, never acted — deferred
       * request-only CoT slot (NUDGE_IDLE). Plan mode and minimal are exempt. */
      if (!t.final_pass && !a->cfg.plan_mode && !a->cfg.depth &&
          a->cfg.tool_profile != CST_TOOLS_MINIMAL && !tools_ran &&
          idle_retries < idle_retry_cap() && step + 1 < a->cfg.max_steps) {
        append_reply(&t, use_body, NULL, meta_json("progress", proto));
        free(hooked_body); idle_retries++; nudge = NUDGE_IDLE; turn_free(&t);
        hook_status(&t, "no tool calls — nudging to act..."); continue;
      }
      append_reply(&t, use_body, NULL, meta_json(NULL, proto));
      free(hooked_body); turn_free(&t); hook_status(&t, "done"); rc = 0; break;
    }
    turn_free(&t);

    /* Empty answer. Two different faults look identical from here, and only
     * one of them is fixed by asking again: a flaky gateway (retry as-is), or
     * the completion cap spent entirely on reasoning — TokenHub then answers
     * 200 with finish_reason "length", content "", and reasoning_tokens equal
     * to the cap. Resending the same cap would burn the same minutes for the
     * same empty body, so that case raises the cap instead. */
    {
      int cut_by_cap =
          st.reasoning_reported && a->cap_tokens > 0 &&
          st.reasoning_tokens >= a->cap_tokens && !t.ncalls;
      int empty_cap = a->cfg.headless ? 4 : 2;
      const char *env_er = hermit_getenv("EMPTY_RETRIES");
      if (env_er && atoi(env_er) > 0)
        empty_cap = atoi(env_er);
      if (cut_by_cap && a->cap_grows) {
        int grown = a->cap_tokens * 2;
        if (grown > CST_MAX_TOKENS_CEILING)
          grown = CST_MAX_TOKENS_CEILING;
        if (grown > a->cap_tokens && step + 1 < a->cfg.max_steps) {
          char msg[192];
          snprintf(msg, sizeof(msg),
                   "all %ld reasoning tokens used the %d-token cap — retrying "
                   "with %d...",
                   st.reasoning_tokens, a->cap_tokens, grown);
          a->cap_tokens = grown;
          empty_retries++;
          nudge = NUDGE_EMPTY;
          hook_status(&t, msg);
          continue;
        }
      }
      if (empty_retries < empty_cap && step + 1 < a->cfg.max_steps) {
        empty_retries++;
        nudge = NUDGE_EMPTY;
        hook_status(&t, "empty response — retrying...");
        continue;
      }
    }
    /* Last resort: surface the latest tool output so the turn isn't blank. */
    if (tools_ran) {
      int n = cst_session_count(a->session);
      for (int i = n - 1; i >= 0; i--) {
        const cst_message_t *m = cst_session_get(a->session, i);
        if (!m->tool_call_id[0] || !m->content)
          continue;
        cst_buf_t b = {0};
        cst_buf_puts(&b, "(Model returned no text; latest tool output follows)\n");
        cst_buf_append(&b, m->content, cst_utf8_floor(m->content,
                                                     strlen(m->content) > 2000
                                                         ? 2000
                                                         : strlen(m->content)));
        append_msg(a, CST_ROLE_ASSISTANT, b.buf, NULL, NULL, NULL,
                   meta_json("fallback", proto));
        cst_buf_free(&b);
        rc = 0;
        break;
      }
      if (rc == 0)
        break;
    }
    snprintf(err, err_sz, "empty model response");
    break;
  }
  if (rc != 0 && !err[0])
    snprintf(err, err_sz, "step limit (%d) reached", a->cfg.max_steps);
  emit_turn_metrics(a, step + (step < a->cfg.max_steps ? 1 : 0), rc,
                    os_now_ms() - turn_t0, err, turn_t0);
  a->hook_effort[0] = 0;
  return rc;
}

int cst_agent_run_turn_ex(cst_agent_t *a, const char *text,
                          const cst_agent_hooks_t *hooks, char *err, size_t n) {
  if (!a || !text) return -1;
  if (hooks && hooks->on_turn_begin)
    hooks->on_turn_begin(text, hooks->userdata);
  /* turn_begin is observation only: the user message is already the turn's
   * input, so a plugin cannot rewrite it (it can answer with nothing). */
  if (cst_pkg_hooks_armed(CST_PLUGIN_HOOK_TURN_BEGIN)) {
    cst_plugin_hook_in_t in;
    memset(&in, 0, sizeof(in));
    in.workspace = a->cfg.workspace_root;
    in.text = text;
    cst_plugin_hook_out_t out;
    cst_pkg_hooks_run(CST_PLUGIN_HOOK_TURN_BEGIN, &in, &out);
    cst_plugin_hook_out_free(&out);
  }
  if (!a->cfg.depth) cst_runtime_begin(a->cfg.runtime, text);
  int rc;
  char *steering = NULL;
  do {
    a->cancel = 0; /* clear previous leg's cancel before running new input */
    rc = run_turn_once(a, steering ? steering : text, hooks, err, n);
    free(steering);
    steering = !a->cfg.depth ? cst_runtime_take_steering(a->cfg.runtime) : NULL;
    if (!a->cfg.depth)
      inject_job_completions(a, a->cfg.protocol);
  } while (steering);
  if (!a->cfg.depth) {
    inject_job_completions(a, a->cfg.protocol);
    char ignored[256];
    char *state = cst_runtime_json(a->cfg.runtime); cJSON *j = state ? cJSON_Parse(state) : NULL;
    const cJSON *status = cJSON_GetObjectItemCaseSensitive(j, "status");
    if (!cJSON_IsString(status) || !strcmp(status->valuestring, "running") || !strcmp(status->valuestring, "idle")) {
      if (cst_runtime_finish(a->cfg.runtime, rc ? "partial" : "completed", rc && err ? err : "", 0, ignored, sizeof(ignored))) {
        /* The turn is over but its completion claim was refused -- most often
         * because a background job it started is still running. Leaving the
         * runtime at "running" made the task look active forever (and every
         * later turn inherited a stale task). Report partial with the reason
         * instead: the jobs keep running and stay readable through task_state. */
        int pending = cst_runtime_blocking_jobs_pending(a->cfg.runtime);
        char why[256];
        if (pending)
          snprintf(why, sizeof(why),
                   "turn ended with %d background job(s) still running", pending);
        else
          snprintf(why, sizeof(why), "%s", ignored);
        char note[256];
        cst_runtime_finish(a->cfg.runtime, "partial",
                           rc && err && err[0] ? err : why, 0, note, sizeof(note));
      }
    }
    cJSON_Delete(j); free(state);
  }
  if (rc != 0 && hooks && hooks->on_error && err && err[0]) {
    const char *kind = a->cancel ? "cancel" : "turn";
    hooks->on_error(kind, err, hooks->userdata);
  }
  if (hooks && hooks->on_turn_end)
    hooks->on_turn_end(rc, (err && err[0]) ? err : NULL, hooks->userdata);
  if (cst_pkg_hooks_armed(CST_PLUGIN_HOOK_TURN_END)) {
    cst_plugin_hook_in_t in;
    memset(&in, 0, sizeof(in));
    in.workspace = a->cfg.workspace_root;
    in.rc = rc;
    in.output = (err && err[0]) ? err : NULL;
    cst_plugin_hook_out_t out;
    cst_pkg_hooks_run(CST_PLUGIN_HOOK_TURN_END, &in, &out);
    /* Queue a short next-turn CoT nudge when the hook suggests one. Core
     * still owns priority: it is only used if no FINAL/EMPTY/IDLE/repair
     * nudge fires first on the next turn. Fail-open: absent/empty is fine. */
    if (out.next_cot && out.next_cot[0]) {
      if (strncmp(out.next_cot, "[system]", 8) == 0)
        snprintf(a->plugin_next_cot, sizeof(a->plugin_next_cot), "%s",
                 out.next_cot);
      else
        snprintf(a->plugin_next_cot, sizeof(a->plugin_next_cot),
                 "[system] %s", out.next_cot);
    }
    cst_plugin_hook_out_free(&out);
  }
  return rc;
}

static int agent_reopen_session(cst_agent_t *a, const char *path) {
  if (cst_runtime_blocking_jobs_pending(a->cfg.runtime)) return -1;
  cst_session_t *ns = cst_session_open(path);
  if (!ns)
    return -1;
  cst_runtime_t *runtime = !a->cfg.depth ? cst_runtime_open(path) : a->cfg.runtime;
  if (!runtime) { cst_session_close(ns); return -1; }
  if (!a->cfg.depth) cst_runtime_close(a->cfg.runtime);
  a->cfg.runtime = runtime;
  cst_session_close(a->session);
  a->session = ns;
  a->turn_no = session_turn_count(a->session);
  a->cur_step = 0;
  cst_agent_pending_clear(a); /* images belong to the session that made them */
  snprintf(a->cfg.session_path, sizeof(a->cfg.session_path), "%s", path);
  cst_metrics_close(a->metrics);
  a->metrics = cst_metrics_open(a->cfg.workspace_root, path);
  agent_reset_prefix_state(a);
  a->nprev = 0;
  a->prefix_off = a->hints_off = a->images_off = 0;
  a->api_style_off = CST_API_CHAT;
  a->api_style_model[0] = 0;
  a->effort_high_only = 0;
  a->effort_high_model[0] = 0;
  memset(&a->usage, 0, sizeof(a->usage));
  memset(&a->turn_usage, 0, sizeof(a->turn_usage));
  ensure_system(a);
  restore_todo(a);
  estimate_tokens(a);
  return 0;
}

int cst_agent_new_session(cst_agent_t *a, char *id_out, size_t id_sz) {
  if (!a)
    return -1;
  if (cst_agent_store_ensure(a->cfg.workspace_root) != 0)
    return -1;
  char id[128], path[4096];
  /* ids are per second: never reopen (and append to) one that exists */
  for (int tries = 0;; tries++) {
    if (tries == 16 || cst_agent_store_new_id(id, sizeof(id)) != 0 ||
        cst_agent_store_path_for_id(a->cfg.workspace_root, id, path,
                                    sizeof(path)) != 0)
      return -1;
    FILE *fp = fopen(path, "rb");
    if (!fp)
      break;
    fclose(fp);
  }
  if (agent_reopen_session(a, path) != 0)
    return -1;
  cst_agent_store_set_current(a->cfg.workspace_root, id);
  if (id_out && id_sz)
    snprintf(id_out, id_sz, "%s", id);
  return 0;
}

int cst_agent_set_workspace(cst_agent_t *a, const char *path, char *err,
                            size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!a || !path || !path[0]) {
    snprintf(err, err_sz, "empty path");
    return -1;
  }
  char abs[sizeof(a->cfg.workspace_root)];
  if (os_realpath(path, abs, sizeof(abs)) != 0) {
    snprintf(err, err_sz, "no such directory: %s", path);
    return -1;
  }
  /* a file, or a tree we may not write to, fails here instead of halfway
   * through the next turn */
  if (cst_agent_store_ensure(abs) != 0) {
    snprintf(err, err_sz, "cannot use as a workspace: %s", abs);
    return -1;
  }
  snprintf(a->cfg.workspace_root, sizeof(a->cfg.workspace_root), "%s", abs);
  /* everything that is kept per workspace follows the new root */
  cst_perms_close(a->perms);
  a->perms = cst_perms_open(a->cfg.workspace_root);
  cst_metrics_close(a->metrics);
  a->metrics = cst_metrics_open(a->cfg.workspace_root,
                                cst_session_path(a->session));
  cst_agent_reload_notes(a);
  ensure_system(a);          /* the prompt names the directory */
  a->last_prompt_tokens = 0; /* the old budget was measured elsewhere */
  return 0;
}

int cst_agent_switch_session(cst_agent_t *a, const char *id) {
  if (!a || !id || !id[0])
    return -1;
  char path[4096];
  if (cst_agent_store_path_for_id(a->cfg.workspace_root, id, path,
                                  sizeof(path)) != 0)
    return -1;
  if (agent_reopen_session(a, path) != 0)
    return -1;
  char bare[128];
  snprintf(bare, sizeof(bare), "%s", id);
  size_t n = strlen(bare);
  if (n > 6 && strcmp(bare + n - 6, ".jsonl") == 0)
    bare[n - 6] = 0;
  cst_agent_store_set_current(a->cfg.workspace_root, bare);
  return 0;
}
