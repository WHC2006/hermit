/* Context compaction: summarise the session with its own prefix so the
 * summary is nearly free (cache hit), falling back to a tail-first blob when
 * that fails. Split out of agent_loop.c; the turn machinery stays there. */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "agent_internal.h"

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_plugins.h"
#include "cst_util.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void acc_feed(const char *data, size_t len, void *ud) {
  cst_buf_append((cst_buf_t *)ud, data, len);
}

#define COMPACT_ASK                                                            \
  "Summarize the coding session so work can continue from the summary "        \
  "alone. Keep: the user's goals, files and paths involved, decisions made, "  \
  "current state (what works, what fails), and open items. Write it in the "   \
  "language the user used. Do not call tools; output only the summary."
/* math mode summarises differently: what matters is not "which files were
 * touched" but the chain of reasoning, so name the settled steps, the step in
 * progress and the answer so far. The point of saying so is that a summary of
 * a proof must not read as if the proof were finished. */
#define COMPACT_ASK_MATH                                                       \
  "Summarize this derivation session so work can continue from the summary "   \
  "alone. Keep: the problem as stated, the definitions and assumptions in "    \
  "force, each step already settled (with its justification) in order, the "   \
  "step in progress, any check that failed and why, and the answer so far if " \
  "there is one. Say explicitly which results are still unverified. Write it " \
  "in the language the user used. Do not call tools; output only the summary."
#define COMPACT_HEAD "[session compacted — summary of earlier conversation]\n"

/* The ask that fits the session being summarised. */
static const char *compact_ask(const cst_agent_t *a) {
  return agent_math_mode(&a->cfg) ? COMPACT_ASK_MATH : COMPACT_ASK;
}

/* The summary request reuses the session's own prefix (system prompt, tools,
 * history) and only appends the ask, so it reads almost entirely from the
 * cache. DeepSeek also gets the summary heading as an assistant prefix. */
static int compact_same_prefix(cst_agent_t *a, cst_buf_t *acc, char *lerr,
                               size_t lerr_sz) {
  const cst_protocol_t proto = a->cfg.protocol;
  req_msgs_t rm;
  char ask[1600];
  snprintf(ask, sizeof(ask), "[cst] %s", compact_ask(a));
  if (agent_build_request_msgs(a, proto, ask, &rm) != 0)
    return -1;
  cst_llm_stats_t st;
  cst_llm_request_t req;
  agent_fill_request(a, &req, &rm, proto);
  req.on_delta = acc_feed;
  req.userdata = acc;
  req.stats = &st;
  char beta[1024];
  int prefix = cst_protocol_is_native(proto) && a->caps.prefix_completion &&
               !a->prefix_off;
  if (prefix) {
    agent_push_prefix(&rm, COMPACT_HEAD);
    agent_beta_base(a->cfg.api_base, beta, sizeof(beta));
    req.api_base = beta;
    req.nmsgs = rm.n;
  }
  int rc = cst_llm_chat_stream(&req, lerr, lerr_sz);
  if (rc != 0 && prefix && !a->cancel &&
      (st.http_status == 400 || st.http_status == 404)) {
    a->prefix_off = 1;
    req.nmsgs = --rm.n;
    rm.ntail--;
    req.api_base = a->cfg.api_base;
    acc->len = 0;
    if (acc->buf)
      acc->buf[0] = 0;
    rc = cst_llm_chat_stream(&req, lerr, lerr_sz);
  }
  agent_account(a, &st);
  agent_req_msgs_free(&rm);
  return rc;
}

/* Fallback: a standalone request carrying a condensed transcript. */
/* Sample the transcript for a summary request. The tail is what matters: the
 * oldest turns have already been survived, while the work in progress — recent
 * tool output and the current instruction — is what the summary must keep. The
 * old version walked forwards from the first message and stopped at 120 KB, so
 * on a long session the summary was built entirely from ancient history. Each
 * frame is cut at 2000 bytes so a few huge tool results cannot crowd out
 * everything else. */
static void build_compact_blob(cst_agent_t *a, cst_buf_t *blob) {
  int n = cst_session_count(a->session);
  /* A derivation step is longer than a code snippet, and cutting it at 2000
   * bytes leaves a summary that reads finished while the algebra is gone. */
  const size_t budget = 120000;
  const size_t per_msg = agent_math_mode(&a->cfg) ? 6000 : 2000;
  cst_buf_puts(blob, compact_ask(a));
  cst_buf_puts(blob, "\n\n---\n");
  size_t used = blob->len;
  int lo = n;
  for (int i = n - 1; i >= 0; i--) {
    const cst_message_t *m = cst_session_get(a->session, i);
    if (!m || m->role == CST_ROLE_SYSTEM)
      continue;
    size_t cl = m->content ? strlen(m->content) : 0;
    if (cl > per_msg)
      cl = cst_utf8_floor(m->content, per_msg);
    if (lo < n && used + cl + 32 > budget)
      break; /* keep at least the newest frame, however big it is */
    used += cl + 32;
    lo = i;
  }
  while (lo < n) { /* never open the sample with an orphan tool result */
    const cst_message_t *m = cst_session_get(a->session, lo);
    if (m && (m->role == CST_ROLE_TOOL ||
              (m->role == CST_ROLE_USER && m->tool_call_id[0])))
      lo++;
    else
      break;
  }
  if (lo > 0)
    cst_buf_printf(blob,
                   "\n[%d earlier message%s left out — summarise the recent "
                   "work, then note what came before it]\n",
                   lo, lo == 1 ? "" : "s");
  for (int i = lo; i < n; i++) {
    const cst_message_t *m = cst_session_get(a->session, i);
    if (!m || m->role == CST_ROLE_SYSTEM)
      continue;
    const char *role = m->role == CST_ROLE_USER
                           ? (m->tool_call_id[0] ? "tool" : "user")
                       : m->role == CST_ROLE_ASSISTANT ? "assistant"
                                                       : "tool";
    const char *c = m->content ? m->content : "";
    size_t cl = strlen(c);
    if (cl > per_msg)
      cl = cst_utf8_floor(c, per_msg);
    cst_buf_printf(blob, "\n[%s]\n", role);
    cst_buf_append(blob, c, cl);
  }
}

/* The sampling compaction would send — exposed for tests, since the ordering
 * bug it replaces was invisible from the outside. */
char *cst_agent_compact_blob(cst_agent_t *a) {
  if (!a || !a->session)
    return NULL;
  cst_buf_t b = {0};
  build_compact_blob(a, &b);
  return cst_buf_steal(&b);
}

static int compact_blob(cst_agent_t *a, cst_buf_t *acc, char *lerr,
                        size_t lerr_sz) {
  cst_buf_t blob = {0};
  build_compact_blob(a, &blob);

  cst_message_t reqs[2];
  memset(reqs, 0, sizeof(reqs));
  reqs[0].role = CST_ROLE_SYSTEM;
  reqs[0].content = (char *)"You summarize coding-agent sessions. No tools.";
  reqs[1].role = CST_ROLE_USER;
  reqs[1].content = blob.buf;

  cst_llm_stats_t st;
  cst_llm_request_t req;
  memset(&req, 0, sizeof(req));
  req.api_base = a->cfg.api_base;
  req.api_key = a->cfg.api_key;
  req.model = a->cfg.model;
  req.reasoning_effort =
      cst_effort_wire(a->cfg.provider, a->cfg.model, a->cfg.effort);
  if (a->effort_high_only && req.reasoning_effort &&
      strcmp(req.reasoning_effort, "xhigh") == 0 &&
      strcmp(a->effort_high_model, a->cfg.model) == 0)
    req.reasoning_effort = "high";
  {
    cst_model_caps_t caps;
    cst_model_caps(a->cfg.provider, a->cfg.api_base, a->cfg.model, &caps);
    req.api_style = caps.api_style;
    if (a->api_style_off == CST_API_RESPONSES &&
        strcmp(a->api_style_model, a->cfg.model) == 0)
      req.api_style = CST_API_RESPONSES;
  }
  req.msgs = reqs;
  req.nmsgs = 2;
  req.on_delta = acc_feed;
  req.userdata = acc;
  req.cancel_flag = &a->cancel;
  req.stats = &st;
  int rc = cst_llm_chat_stream(&req, lerr, lerr_sz);
  cst_buf_free(&blob);
  agent_account(a, &st);
  return rc;
}

/* Strip <think>...</think> blocks and surrounding blanks; returns the
 * length left. */
static size_t clean_summary(cst_buf_t *acc) {
  if (!acc->buf)
    return 0;
  char *src = acc->buf, *dst = acc->buf;
  while (*src) {
    if (strncmp(src, "<think>", 7) == 0) {
      char *end = strstr(src, "</think>");
      if (end) {
        src = end + 8;
        continue;
      }
    }
    *dst++ = *src++;
  }
  *dst = 0;
  acc->len = (size_t)(dst - acc->buf);
  while (acc->len > 0 &&
         (acc->buf[acc->len - 1] == '\n' || acc->buf[acc->len - 1] == ' '))
    acc->buf[--acc->len] = 0;
  return acc->len;
}

int cst_agent_compact(cst_agent_t *a, char *err, size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!a || !a->session)
    return -1;

  int n = cst_session_count(a->session);
  if (n <= 1) {
    snprintf(err, err_sz, "nothing to compact");
    return -1;
  }

  /* Re-sending the whole oversized transcript on the cache-prefix route has
   * no size bound: past 70% of the window it is certain to be rejected, so go
   * straight to the bounded tail sample. */
  int use_prefix = 1;
  long win = cst_model_context_tokens(a->cfg.model);
  if (win > 0 && agent_approx_tokens(a, 0, n) * 100 > win * 70)
    use_prefix = 0;

  cst_buf_t acc = {0};
  char lerr[512];
  lerr[0] = 0;
  int rc;
  if (use_prefix) {
    rc = compact_same_prefix(a, &acc, lerr, sizeof(lerr));
    if ((rc != 0 || clean_summary(&acc) < 8) && !a->cancel) {
      cst_buf_free(&acc);
      lerr[0] = 0;
      rc = compact_blob(a, &acc, lerr, sizeof(lerr));
      if (rc == 0)
        clean_summary(&acc);
    }
  } else {
    rc = compact_blob(a, &acc, lerr, sizeof(lerr));
    if (rc == 0)
      clean_summary(&acc);
  }
  if (rc != 0 || acc.len == 0) {
    cst_buf_free(&acc);
    snprintf(err, err_sz, "compact llm: %s", lerr[0] ? lerr : "empty");
    return -1;
  }
  if (acc.len < 8) {
    cst_buf_free(&acc);
    snprintf(err, err_sz, "compact produced empty summary");
    return -1;
  }

  const char *body = agent_trim_left(acc.buf);
  if (strncmp(body, COMPACT_HEAD, strlen(COMPACT_HEAD) - 1) == 0)
    body += strlen(COMPACT_HEAD) - 1;
  cst_buf_t summary = {0};
  cst_buf_printf(&summary, COMPACT_HEAD "%s", agent_trim_left(body));
  cst_buf_free(&acc);

  /* A plugin may rewrite the summary (redaction, or its own headings). The
   * heading is re-added, and a rewrite that loses the point is refused. */
  if (cst_plugin_hook_armed(CST_PLUGIN_HOOK_COMPACT)) {
    cst_plugin_hook_in_t in;
    memset(&in, 0, sizeof(in));
    in.workspace = a->cfg.workspace_root;
    in.output = summary.buf ? summary.buf : "";
    cst_plugin_hook_out_t out;
    cst_plugin_hook_run(CST_PLUGIN_HOOK_COMPACT, &in, &out);
    if (out.output && strlen(out.output) >= 8) {
      const char *b2 = agent_trim_left(out.output);
      if (strncmp(b2, COMPACT_HEAD, strlen(COMPACT_HEAD) - 1) == 0)
        b2 += strlen(COMPACT_HEAD) - 1;
      cst_buf_free(&summary);
      cst_buf_printf(&summary, COMPACT_HEAD "%s", agent_trim_left(b2));
    }
    cst_plugin_hook_out_free(&out);
  }

  /* Compaction replaces the whole transcript; keep the old one beside the
   * session file so the history is still recoverable. Best effort: a full
   * disk must not stop compaction from rescuing the context window. */
  {
    const char *sp = cst_session_path(a->session);
    if (sp && sp[0]) {
      char arch[OS_PATH_MAX];
      if (snprintf(arch, sizeof(arch), "%s.archive", sp) <
          (int)sizeof(arch)) {
        FILE *in = fopen(sp, "rb");
        FILE *out = in ? fopen(arch, "ab") : NULL;
        if (in && out) {
          char buf[8192];
          size_t got;
          while ((got = fread(buf, 1, sizeof(buf), in)) > 0)
            fwrite(buf, 1, got, out);
          fputc('\n', out);
        }
        if (out)
          fclose(out);
        if (in)
          fclose(in);
      }
    }
  }

  pstate_t st;
  cst_message_t keep[2];
  memset(keep, 0, sizeof(keep));
  keep[0].role = CST_ROLE_SYSTEM;
  keep[0].content = agent_frozen_prompt(a, &st);
  keep[0].meta_json = agent_system_meta(a, &st);
  keep[1].role = CST_ROLE_USER;
  keep[1].content = summary.buf;
  rc = cst_session_rewrite(a->session, keep, 2);
  free(keep[0].content);
  free(keep[0].meta_json);
  cst_buf_free(&summary);
  if (rc != 0) {
    snprintf(err, err_sz, "rewrite session failed");
    return -1;
  }
  agent_reset_prefix_state(a);
  return 0;
}
