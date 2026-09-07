#include "cst_agent.h"
#include "mm_tool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *cst_agent_system_prompt(void) {
  return "You are CST-Agent, a coding assistant in a local workspace.\n"
         "Reply in the user's language. Be concise.\n"
         "\n"
         "Allowed tools ONLY: read_file, run_shell, write_file, apply_patch.\n"
         "Never invent other tool names (e.g. never call a tool named cmd).\n"
         "\n"
         "Prefer native function tools when the API offers them "
         "(read_file path; run_shell cmd; write_file path+content; "
         "apply_patch patch).\n"
         "XML fallback format (exact):\n"
         "<minimax:tool_call>\n"
         "invoke read_file\n"
         "<arg name=\"path\">agent/README.md</arg>\n"
         "</minimax:tool_call>\n"
         "\n"
         "This workspace often has top-level dirs agent/ and SD/.\n"
         "If README.md is missing at root, try agent/README.md or:\n"
         "invoke run_shell with <arg name=\"cmd\">ls -la</arg>\n"
         "\n"
         "Workflow for summarize/explore:\n"
         "1) Prefer few tool calls; stop when you can answer.\n"
         "2) If a tool fails, try one different path — then answer.\n"
         "3) After enough context, write the final answer in plain text only.\n"
         "4) Never repeat a tool+args you already ran.\n"
         "Workflow for fix/implement tasks:\n"
         "1) Read the relevant files, then write/patch, then run tests via shell.\n"
         "2) You may use several tool rounds; finish with a short Chinese summary.\n";
}

static int tool_allowed(const char *name) {
  if (!name || !name[0])
    return 0;
  return strcmp(name, "read_file") == 0 || strcmp(name, "run_shell") == 0 ||
         strcmp(name, "write_file") == 0 || strcmp(name, "apply_patch") == 0;
}

static void tool_fingerprint(const ctl_tool_call_t *c, char *out, size_t n) {
  out[0] = 0;
  if (!c)
    return;
  size_t used = 0;
  int k = snprintf(out + used, n - used, "%s", c->name);
  if (k > 0)
    used += (size_t)k;
  for (int i = 0; i < c->nargs && used + 2 < n; i++) {
    k = snprintf(out + used, n - used, "|%s=", c->args[i].key);
    if (k > 0)
      used += (size_t)k;
    if (c->args[i].value) {
      k = snprintf(out + used, n - used, "%s", c->args[i].value);
      if (k > 0)
        used += (size_t)k;
    }
  }
}

#define FP_MAX 32
#define FP_LEN 256
/* Session/TUI keep full write diffs; LLM request truncates separately. */
#define TOOL_OUT_CAP (48 * 1024)

/* OpenCode max-steps style: after tools, ban further tools and demand text. */
static const char *FINAL_NUDGE =
    "[系统] CRITICAL — 工具结果已在上文。\n"
    "1) 禁止再次调用任何工具（不要输出 <minimax:tool_call>）。\n"
    "2) 必须用中文纯文本回答用户问题，基于上述工具输出做总结。\n"
    "3) 不要只输出思考或标签。\n";

static const char *EMPTY_NUDGE =
    "[系统] 上一轮没有产生可见回答。请立刻用中文直接回答；"
    "若缺文件信息再调用 read_file 读 agent/README.md。";

static const char *CONTINUE_FIX_NUDGE =
    "[系统] 还没有完成修改。请继续调用工具：用 write_file 或 apply_patch 改代码，"
    "再用 run_shell 执行 make test；通过后再用中文简短说明。";

static const char *RETRY_ANSWER_NUDGE =
    "[系统] 你的上一轮回复为空或只有无效标签。"
    "请立刻用中文写出完整总结，禁止工具调用。";

static int text_is_meaningful(const char *s, size_t n) {
  size_t letters = 0;
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c > 0x20)
      letters++;
  }
  /* ~几字中文即可；过严会导致工具后短答被当成空。 */
  return letters >= 4;
}

/* Strip MiniMax tool markup leftovers from assistant text. */
static void strip_tool_markup(char *s, size_t *len_io) {
  if (!s || !len_io)
    return;
  static const char *tags[] = {
      "</minimax:tool_call>",
      "<minimax:tool_call>",
      "</minimax:toolcall>",
      "<minimax:toolcall>",
      NULL,
  };
  for (int t = 0; tags[t]; t++) {
    const char *tag = tags[t];
    size_t olen = strlen(tag);
    char *p = s;
    while ((p = strstr(p, tag)) != NULL) {
      size_t rest = *len_io - (size_t)(p - s) - olen;
      memmove(p, p + olen, rest + 1);
      *len_io -= olen;
    }
  }
}


typedef struct {
  char *text_acc;
  size_t text_len;
  size_t text_cap;
  ctl_tool_call_t **calls;
  int ncalls;
  int ncalls_cap;
  int n_native; /* calls added via on_native_tool */
  int parse_error;
  char err[256];
  const cst_agent_hooks_t *hooks;
} sink_t;

static ctl_tool_call_t *deep_copy_call(const ctl_tool_call_t *src) {
  ctl_tool_call_t *d = calloc(1, sizeof(*d));
  if (!d)
    return NULL;
  memcpy(d->id, src->id, sizeof(d->id));
  memcpy(d->name, src->name, sizeof(d->name));
  d->nargs = src->nargs;
  for (int i = 0; i < src->nargs; i++) {
    memcpy(d->args[i].key, src->args[i].key, sizeof(d->args[i].key));
    d->args[i].value_len = src->args[i].value_len;
    d->args[i].value = malloc(src->args[i].value_len + 1);
    if (!d->args[i].value) {
      for (int j = 0; j < i; j++)
        free(d->args[j].value);
      free(d);
      return NULL;
    }
    if (src->args[i].value_len)
      memcpy(d->args[i].value, src->args[i].value, src->args[i].value_len);
    d->args[i].value[src->args[i].value_len] = 0;
  }
  return d;
}

static void free_call(ctl_tool_call_t *c) {
  if (!c)
    return;
  for (int i = 0; i < c->nargs; i++)
    free(c->args[i].value);
  free(c);
}

static void sink_free(sink_t *s) {
  free(s->text_acc);
  for (int i = 0; i < s->ncalls; i++)
    free_call(s->calls[i]);
  free(s->calls);
  memset(s, 0, sizeof(*s));
}

static void hook_status(const sink_t *s, const char *msg) {
  if (s->hooks && s->hooks->on_status)
    s->hooks->on_status(msg, s->hooks->userdata);
}

static void on_ctl(const ctl_event_t *ev, void *ud) {
  sink_t *s = ud;
  if (ev->type == CTL_EV_TEXT && ev->text && ev->text_len) {
    if (s->text_len + ev->text_len + 1 > s->text_cap) {
      size_t nc = s->text_cap ? s->text_cap * 2 : 4096;
      while (nc < s->text_len + ev->text_len + 1)
        nc *= 2;
      char *nb = realloc(s->text_acc, nc);
      if (!nb)
        return;
      s->text_acc = nb;
      s->text_cap = nc;
    }
    memcpy(s->text_acc + s->text_len, ev->text, ev->text_len);
    s->text_len += ev->text_len;
    s->text_acc[s->text_len] = 0;
    if (s->hooks && s->hooks->on_assistant_delta)
      s->hooks->on_assistant_delta(ev->text, ev->text_len, s->hooks->userdata);
  } else if (ev->type == CTL_EV_CALL_OPEN && ev->call) {
    if (!tool_allowed(ev->call->name))
      return;
    if (s->hooks && s->hooks->on_tool_event)
      s->hooks->on_tool_event("open", ev->call, NULL, s->hooks->userdata);
  } else if (ev->type == CTL_EV_ARG && ev->call) {
    if (!tool_allowed(ev->call->name))
      return;
    if (s->hooks && s->hooks->on_tool_event)
      s->hooks->on_tool_event("arg", ev->call, NULL, s->hooks->userdata);
  } else if (ev->type == CTL_EV_CALL_READY && ev->call) {
    /* Prefer native tool_calls; skip XML duplicates when native already fired. */
    if (s->n_native > 0)
      return;
    if (!tool_allowed(ev->call->name)) {
      /* Ignore unknown tools (e.g. spurious "cmd") instead of looping. */
      if (s->hooks && s->hooks->on_status) {
        char msg[128];
        snprintf(msg, sizeof(msg), "ignored unknown tool: %s", ev->call->name);
        s->hooks->on_status(msg, s->hooks->userdata);
      }
      return;
    }
    if (s->hooks && s->hooks->on_tool_event)
      s->hooks->on_tool_event("ready", ev->call, NULL, s->hooks->userdata);
    ctl_tool_call_t *cp = deep_copy_call(ev->call);
    if (!cp)
      return;
    if (s->ncalls >= s->ncalls_cap) {
      int nc = s->ncalls_cap ? s->ncalls_cap * 2 : 4;
      ctl_tool_call_t **narr =
          realloc(s->calls, (size_t)nc * sizeof(ctl_tool_call_t *));
      if (!narr) {
        free_call(cp);
        return;
      }
      s->calls = narr;
      s->ncalls_cap = nc;
    }
    s->calls[s->ncalls++] = cp;
  } else if (ev->type == CTL_EV_ERROR) {
    s->parse_error = 1;
    snprintf(s->err, sizeof(s->err), "%s", ev->error ? ev->error : "ctl error");
  }
}

/* Strip MiniMax <think>...</think>; route visible text through MiniMax tool
 * scanner then CTL. */
typedef struct {
  ctl_parser_t *parser;
  mm_scan_t *mm;
  sink_t *sink;
  const cst_agent_hooks_t *hooks;
  int in_think;
  char tagbuf[16];
  size_t taglen;
} delta_ctx_t;

static void on_mm(const ctl_event_t *ev, void *ud) {
  delta_ctx_t *d = ud;
  if (ev->type == CTL_EV_TEXT && ev->text && ev->text_len) {
    ctl_parser_feed(d->parser, ev->text, ev->text_len);
  } else if (ev->type == CTL_EV_CALL_OPEN || ev->type == CTL_EV_CALL_READY ||
             ev->type == CTL_EV_ARG || ev->type == CTL_EV_ERROR) {
    on_ctl(ev, d->sink);
  }
}

static void feed_visible(delta_ctx_t *d, const char *data, size_t len) {
  if (!len)
    return;
  if (d->mm)
    mm_scan_feed(d->mm, data, len);
  else
    ctl_parser_feed(d->parser, data, len);
}

static int sink_push_call(sink_t *s, ctl_tool_call_t *cp) {
  if (!s || !cp)
    return -1;
  if (s->ncalls >= s->ncalls_cap) {
    int nc = s->ncalls_cap ? s->ncalls_cap * 2 : 4;
    ctl_tool_call_t **narr =
        realloc(s->calls, (size_t)nc * sizeof(ctl_tool_call_t *));
    if (!narr)
      return -1;
    s->calls = narr;
    s->ncalls_cap = nc;
  }
  s->calls[s->ncalls++] = cp;
  return 0;
}

static void on_native_tool(const char *id, const char *name,
                           const char *args_json, void *ud) {
  delta_ctx_t *d = ud;
  sink_t *s = d ? d->sink : NULL;
  if (!s || !name)
    return;
  if (!tool_allowed(name)) {
    if (s->hooks && s->hooks->on_status) {
      char msg[128];
      snprintf(msg, sizeof(msg), "ignored unknown tool: %s", name);
      s->hooks->on_status(msg, s->hooks->userdata);
    }
    return;
  }
  ctl_tool_call_t tmp = {0};
  if (cst_tool_call_from_native(&tmp, id, name, args_json) != 0)
    return;
  if (!tmp.id[0])
    snprintf(tmp.id, sizeof(tmp.id), "native_%d", s->n_native + 1);
  if (s->hooks && s->hooks->on_tool_event)
    s->hooks->on_tool_event("ready", &tmp, NULL, s->hooks->userdata);
  ctl_tool_call_t *cp = deep_copy_call(&tmp);
  for (int i = 0; i < tmp.nargs; i++)
    free(tmp.args[i].value);
  if (!cp)
    return;
  if (sink_push_call(s, cp) != 0) {
    free_call(cp);
    return;
  }
  s->n_native++;
}

static void on_delta(const char *data, size_t len, void *ud) {
  delta_ctx_t *d = ud;
  for (size_t i = 0; i < len; i++) {
    char c = data[i];
    if (!d->in_think) {
      if (c == '<') {
        d->tagbuf[0] = '<';
        d->taglen = 1;
        continue;
      }
      if (d->taglen > 0) {
        if (d->taglen + 1 < sizeof(d->tagbuf))
          d->tagbuf[d->taglen++] = c;
        else {
          feed_visible(d, d->tagbuf, d->taglen);
          d->taglen = 0;
          feed_visible(d, &c, 1);
          continue;
        }
        d->tagbuf[d->taglen] = 0;
        if (d->taglen == 7 && strncmp(d->tagbuf, "<think>", 7) == 0) {
          d->in_think = 1;
          d->taglen = 0;
          continue;
        }
        /* not a think open — if cannot be prefix of <think>, flush */
        if (strncmp("<think>", d->tagbuf, d->taglen) != 0) {
          feed_visible(d, d->tagbuf, d->taglen);
          d->taglen = 0;
        }
        continue;
      }
      feed_visible(d, &c, 1);
    } else {
      /* in think: look for </think>; do NOT feed mm/ctl (avoids UTF-8
       * keep-buffer contamination into the visible answer). */
      if (c == '<') {
        d->tagbuf[0] = '<';
        d->taglen = 1;
        continue;
      }
      if (d->taglen > 0) {
        if (d->taglen + 1 < sizeof(d->tagbuf))
          d->tagbuf[d->taglen++] = c;
        else {
          if (d->hooks && d->hooks->on_think_delta)
            d->hooks->on_think_delta(d->tagbuf, d->taglen, d->hooks->userdata);
          d->taglen = 0;
          if (d->hooks && d->hooks->on_think_delta)
            d->hooks->on_think_delta(&c, 1, d->hooks->userdata);
          continue;
        }
        d->tagbuf[d->taglen] = 0;
        if (d->taglen == 8 && strncmp(d->tagbuf, "</think>", 8) == 0) {
          d->in_think = 0;
          d->taglen = 0;
          continue;
        }
        if (strncmp("</think>", d->tagbuf, d->taglen) != 0) {
          if (d->hooks && d->hooks->on_think_delta)
            d->hooks->on_think_delta(d->tagbuf, d->taglen, d->hooks->userdata);
          d->taglen = 0;
        }
        continue;
      }
      if (d->hooks && d->hooks->on_think_delta)
        d->hooks->on_think_delta(&c, 1, d->hooks->userdata);
    }
  }
}

struct cst_agent {
  cst_agent_config_t cfg;
  cst_session_t *session;
  volatile int cancel;
};

cst_agent_t *cst_agent_create(const cst_agent_config_t *cfg) {
  if (!cfg)
    return NULL;
  cst_agent_t *a = calloc(1, sizeof(*a));
  if (!a)
    return NULL;
  a->cfg = *cfg;
  a->session = cst_session_open(cfg->session_path[0] ? cfg->session_path
                                                     : "session.jsonl");
  if (!a->session) {
    free(a);
    return NULL;
  }
  /* Only seed system once per process session object (file may already have
   * history from prior runs — still append system for this in-memory view). */
  if (cst_session_count(a->session) == 0) {
    cst_message_t sys = {0};
    sys.role = CST_ROLE_SYSTEM;
    sys.content = (char *)cst_agent_system_prompt();
    cst_session_append(a->session, &sys);
  }
  return a;
}

void cst_agent_destroy(cst_agent_t *a) {
  if (!a)
    return;
  cst_session_close(a->session);
  free(a);
}

cst_session_t *cst_agent_session(cst_agent_t *a) {
  return a ? a->session : NULL;
}

const cst_agent_config_t *cst_agent_config(const cst_agent_t *a) {
  return a ? &a->cfg : NULL;
}

cst_agent_config_t *cst_agent_config_mut(cst_agent_t *a) {
  return a ? &a->cfg : NULL;
}

void cst_agent_request_cancel(cst_agent_t *a) {
  if (a)
    a->cancel = 1;
}

int cst_agent_run_turn(cst_agent_t *a, const char *user_text, char *err,
                       size_t err_sz) {
  return cst_agent_run_turn_ex(a, user_text, NULL, err, err_sz);
}

int cst_agent_run_turn_ex(cst_agent_t *a, const char *user_text,
                          const cst_agent_hooks_t *hooks, char *err,
                          size_t err_sz) {
  if (err && err_sz)
    err[0] = 0;
  if (!a || !user_text)
    return -1;

  a->cancel = 0;

  cst_message_t um = {0};
  um.role = CST_ROLE_USER;
  um.content = (char *)user_text;
  if (cst_session_append(a->session, &um) != 0) {
    if (err)
      snprintf(err, err_sz, "session append failed");
    return -1;
  }

  const int max_iters = 6;
  char seen_fp[FP_MAX][FP_LEN];
  int nseen = 0;
  int tool_rounds = 0;
  int force_answer = 0;
  int empty_retries = 0;
  int answer_retries = 0;
  int tools_ran = 0; /* OpenCode: after tools, must continue until text */

  for (int iter = 0; iter < max_iters; iter++) {
    if (force_answer) {
      cst_message_t nudge = {0};
      nudge.role = CST_ROLE_USER;
      nudge.content =
          (char *)(answer_retries > 0 ? RETRY_ANSWER_NUDGE : FINAL_NUDGE);
      cst_session_append(a->session, &nudge);
    }

    sink_t sink = {0};
    sink.hooks = hooks;
    ctl_parser_t *parser = ctl_parser_create(on_ctl, &sink);
    if (!parser) {
      if (err)
        snprintf(err, err_sz, "parser create failed");
      return -1;
    }
    delta_ctx_t dctx = {0};
    dctx.parser = parser;
    dctx.sink = &sink;
    dctx.hooks = hooks;
    dctx.mm = mm_scan_create(on_mm, &dctx);
    if (!dctx.mm) {
      ctl_parser_destroy(parser);
      if (err)
        snprintf(err, err_sz, "mm scanner create failed");
      return -1;
    }

    int n = cst_session_count(a->session);
    /* system + last CST_AGENT_CTX_WINDOW non-system messages */
    int nonsys = 0;
    int have_sys = 0;
    for (int i = 0; i < n; i++) {
      const cst_message_t *m = cst_session_get(a->session, i);
      if (m->role == CST_ROLE_SYSTEM)
        have_sys = 1;
      else
        nonsys++;
    }
    int skip_nonsys = 0;
    if (nonsys > CST_AGENT_CTX_WINDOW)
      skip_nonsys = nonsys - CST_AGENT_CTX_WINDOW;
    int extra = have_sys ? 0 : 1;
    cst_message_t *msgs = calloc((size_t)(n + extra), sizeof(cst_message_t));
    if (!msgs) {
      mm_scan_destroy(dctx.mm);
      ctl_parser_destroy(parser);
      return -1;
    }
    int mi = 0;
    if (!have_sys) {
      msgs[mi].role = CST_ROLE_SYSTEM;
      msgs[mi].content = (char *)cst_agent_system_prompt();
      mi++;
    }
    int skipped = 0;
    for (int i = 0; i < n; i++) {
      const cst_message_t *m = cst_session_get(a->session, i);
      if (m->role == CST_ROLE_SYSTEM) {
        msgs[mi++] = *m;
        continue;
      }
      if (skipped < skip_nonsys) {
        skipped++;
        continue;
      }
      msgs[mi++] = *m;
    }
    /* Drop leading orphan tool results (no preceding assistant tool_calls). */
    {
      int sys_end = 0;
      while (sys_end < mi && msgs[sys_end].role == CST_ROLE_SYSTEM)
        sys_end++;
      while (sys_end < mi && msgs[sys_end].role == CST_ROLE_TOOL) {
        for (int j = sys_end; j + 1 < mi; j++)
          msgs[j] = msgs[j + 1];
        mi--;
      }
    }

    hook_status(&sink, force_answer ? "final answer pass..." : "calling model...");

    cst_llm_request_t req = {0};
    req.api_base = a->cfg.api_base;
    req.api_key = a->cfg.api_key;
    req.model = a->cfg.model;
    req.msgs = msgs;
    req.nmsgs = mi;
    req.on_delta = on_delta;
    req.on_native_tool = on_native_tool;
    req.userdata = &dctx;
    req.enable_tools = 1; /* keep tools[] schema even on force-answer */
    req.tool_choice_none = force_answer;
    req.cancel_flag = &a->cancel;

    char lerr[512];
    int lrc = cst_llm_chat_stream(&req, lerr, sizeof(lerr));
    free(msgs);
    if (lrc != 0) {
      mm_scan_destroy(dctx.mm);
      ctl_parser_destroy(parser);
      sink_free(&sink);
      if (err)
        snprintf(err, err_sz, "llm: %s", lerr);
      return -1;
    }

    if (!dctx.in_think && dctx.taglen)
      feed_visible(&dctx, dctx.tagbuf, dctx.taglen);

    mm_scan_finish(dctx.mm);
    mm_scan_destroy(dctx.mm);
    dctx.mm = NULL;

    ctl_status_t fr = ctl_parser_finish(parser);
    ctl_parser_destroy(parser);

    /* Meaningful assistant text after orphan-tag cleanup.
     * If there are tool calls, defer append so we can attach tool_calls_json. */
    int has_text = 0;
    char *text_body = NULL;
    if (sink.text_acc && sink.text_len) {
      strip_tool_markup(sink.text_acc, &sink.text_len);
      if (text_is_meaningful(sink.text_acc, sink.text_len)) {
        size_t i = 0;
        while (i < sink.text_len &&
               (sink.text_acc[i] == ' ' || sink.text_acc[i] == '\n' ||
                sink.text_acc[i] == '\r' || sink.text_acc[i] == '\t'))
          i++;
        if (i < sink.text_len) {
          text_body = sink.text_acc + i;
          has_text = 1;
        }
      }
    }
    if (has_text && sink.ncalls == 0) {
      cst_message_t am = {0};
      am.role = CST_ROLE_ASSISTANT;
      am.content = text_body;
      cst_session_append(a->session, &am);
    }

    if ((sink.parse_error || fr != CTL_OK) && sink.ncalls == 0) {
      if (has_text) {
        hook_status(&sink, "done (text only)");
        sink_free(&sink);
        return 0;
      }
      /* Incomplete CTL but we may still need an answer after tools. */
      if (!tools_ran) {
        if (err)
          snprintf(err, err_sz, "ctl: %s",
                   sink.err[0] ? sink.err : "incomplete");
        sink_free(&sink);
        return -1;
      }
    }

    /*
     * OpenCode: finish=stop with no pending tools ends the loop.
     * Gap we fill: empty text AFTER tools must NOT end — force text.
     */
    if (force_answer) {
      /* Drop any further tool calls on the answer pass. */
      sink.ncalls = 0;
      if (has_text) {
        hook_status(&sink, "done");
        sink_free(&sink);
        return 0;
      }
      sink_free(&sink);
      if (answer_retries < 2) {
        answer_retries++;
        if (hooks && hooks->on_status)
          hooks->on_status("empty after tools — forcing answer...",
                           hooks->userdata);
        continue;
      }
      /* Last resort: surface last tool output so the turn isn't blank. */
      if (tools_ran) {
        int n = cst_session_count(a->session);
        for (int i = n - 1; i >= 0; i--) {
          const cst_message_t *m = cst_session_get(a->session, i);
          if (!m || m->role != CST_ROLE_TOOL || !m->content)
            continue;
          char *syn = malloc(strlen(m->content) + 128);
          if (syn) {
            snprintf(syn, strlen(m->content) + 128,
                     "（模型未返回正文，以下为最近工具输出摘要）\n%.2000s",
                     m->content);
            cst_message_t am = {0};
            am.role = CST_ROLE_ASSISTANT;
            am.content = syn;
            cst_session_append(a->session, &am);
            free(syn);
          }
          if (hooks && hooks->on_status)
            hooks->on_status("empty answer — showing tool output fallback",
                             hooks->userdata);
          return 0;
        }
      }
      if (err)
        snprintf(err, err_sz, "empty model response");
      return -1;
    }

    if (sink.ncalls == 0) {
      if (has_text) {
        hook_status(&sink, "done");
        sink_free(&sink);
        return 0;
      }
      sink_free(&sink);
      /* Empty after tools: if rounds remain, nudge to keep fixing — do not
       * ban tools yet (coding tasks need write/test after read). */
      if (tools_ran && tool_rounds < 4) {
        cst_message_t nudge = {0};
        nudge.role = CST_ROLE_USER;
        nudge.content = (char *)CONTINUE_FIX_NUDGE;
        cst_session_append(a->session, &nudge);
        if (hooks && hooks->on_status)
          hooks->on_status("continuing after tools…", hooks->userdata);
        continue;
      }
      if (tools_ran) {
        force_answer = 1;
        if (hooks && hooks->on_status)
          hooks->on_status("tools done — requesting final answer...",
                           hooks->userdata);
        continue;
      }
      if (empty_retries < 2) {
        empty_retries++;
        cst_message_t nudge = {0};
        nudge.role = CST_ROLE_USER;
        nudge.content = (char *)EMPTY_NUDGE;
        cst_session_append(a->session, &nudge);
        if (hooks && hooks->on_status)
          hooks->on_status("empty response — retrying...", hooks->userdata);
        continue;
      }
      if (err)
        snprintf(err, err_sz, "empty model response");
      return -1;
    }

    /* Have tool calls — execute (OpenCode continues while tools pending). */
    int executed = 0;

    /* Ensure every call has a non-empty id (API requires tool_call_id match). */
    for (int i = 0; i < sink.ncalls; i++) {
      ctl_tool_call_t *c = sink.calls[i];
      if (!c->id[0])
        snprintf(c->id, sizeof(c->id), "call_%d", i + 1);
    }

    /* MiniMax/OpenAI: assistant tool_calls must precede role=tool results. */
    {
      size_t cap = 1024;
      char *tcj = malloc(cap);
      if (tcj) {
        size_t len = 0;
        tcj[len++] = '[';
        tcj[len] = 0;
        int first = 1;
        for (int i = 0; i < sink.ncalls; i++) {
          ctl_tool_call_t *c = sink.calls[i];
          if (!tool_allowed(c->name))
            continue;
          /* Rebuild arguments object from args */
          char argsbuf[4096];
          size_t al = 0;
          argsbuf[al++] = '{';
          for (int ai = 0; ai < c->nargs; ai++) {
            if (ai)
              argsbuf[al++] = ',';
            al += (size_t)snprintf(argsbuf + al, sizeof(argsbuf) - al,
                                   "\"%s\":\"", c->args[ai].key);
            const char *v = c->args[ai].value ? c->args[ai].value : "";
            for (; *v && al + 8 < sizeof(argsbuf); v++) {
              if (*v == '"' || *v == '\\') {
                argsbuf[al++] = '\\';
                argsbuf[al++] = *v;
              } else if (*v == '\n') {
                argsbuf[al++] = '\\';
                argsbuf[al++] = 'n';
              } else {
                argsbuf[al++] = *v;
              }
            }
            argsbuf[al++] = '"';
          }
          argsbuf[al++] = '}';
          argsbuf[al] = 0;

          char piece[4600];
          int pn = snprintf(
              piece, sizeof(piece),
              "%s{\"id\":\"%s\",\"type\":\"function\",\"function\":{\"name\":\"%s\","
              "\"arguments\":",
              first ? "" : ",", c->id, c->name);
          first = 0;
          size_t need = len + (size_t)pn + al + 8;
          if (need > cap) {
            while (cap < need)
              cap *= 2;
            char *nb = realloc(tcj, cap);
            if (!nb)
              break;
            tcj = nb;
          }
          memcpy(tcj + len, piece, (size_t)pn);
          len += (size_t)pn;
          /* arguments value must be a JSON string containing the object */
          tcj[len++] = '"';
          for (size_t k = 0; k < al; k++) {
            char ch = argsbuf[k];
            if (ch == '"' || ch == '\\') {
              tcj[len++] = '\\';
              tcj[len++] = ch;
            } else if (ch == '\n') {
              tcj[len++] = '\\';
              tcj[len++] = 'n';
            } else {
              tcj[len++] = ch;
            }
          }
          tcj[len++] = '"';
          tcj[len++] = '}';
          tcj[len++] = '}';
          tcj[len] = 0;
        }
        if (!first) {
          if (len + 2 > cap) {
            char *nb = realloc(tcj, len + 2);
            if (nb) {
              tcj = nb;
              cap = len + 2;
            }
          }
          tcj[len++] = ']';
          tcj[len] = 0;
          cst_message_t am = {0};
          am.role = CST_ROLE_ASSISTANT;
          am.content = text_body ? text_body : (char *)"";
          am.tool_calls_json = tcj;
          cst_session_append(a->session, &am);
        }
        free(tcj);
      }
    }

    for (int i = 0; i < sink.ncalls; i++) {
      ctl_tool_call_t *c = sink.calls[i];
      if (!tool_allowed(c->name))
        continue;

      char fp[FP_LEN];
      tool_fingerprint(c, fp, sizeof(fp));
      int dup = 0;
      for (int j = 0; j < nseen; j++) {
        if (strcmp(seen_fp[j], fp) == 0) {
          dup = 1;
          break;
        }
      }
      if (dup) {
        if (hooks && hooks->on_status)
          hooks->on_status("skip duplicate tool", hooks->userdata);
        /* Still pair a tool result so the API accepts the prior tool_calls. */
        cst_message_t tm = {0};
        tm.role = CST_ROLE_TOOL;
        snprintf(tm.tool_call_id, sizeof(tm.tool_call_id), "%s", c->id);
        snprintf(tm.tool_name, sizeof(tm.tool_name), "%s", c->name);
        tm.content = (char *)"skipped duplicate tool call";
        cst_session_append(a->session, &tm);
        executed++;
        continue;
      }
      if (nseen < FP_MAX)
        snprintf(seen_fp[nseen++], FP_LEN, "%s", fp);

      /* Permission gate for shell / write tools */
      int is_shell = strcmp(c->name, "run_shell") == 0;
      int is_write = strcmp(c->name, "write_file") == 0 ||
                     strcmp(c->name, "apply_patch") == 0;
      if (is_shell || is_write) {
        char detail[256];
        detail[0] = 0;
        for (int ai = 0; ai < c->nargs && !detail[0]; ai++) {
          if (c->args[ai].value) {
            snprintf(detail, sizeof(detail), "%s=%s", c->args[ai].key,
                     c->args[ai].value);
          }
        }
        int allow = 1;
        int need_confirm =
            is_shell ? a->cfg.confirm_shell : a->cfg.confirm_write;
        if (hooks && hooks->on_permission) {
          allow = hooks->on_permission(c->name, detail[0] ? detail : c->name,
                                       hooks->userdata);
        } else if (need_confirm && !a->cfg.auto_approve) {
          /* No interactive hook: deny when confirmation required. */
          allow = 0;
        }
        if (!allow) {
          cst_message_t tm = {0};
          tm.role = CST_ROLE_TOOL;
          snprintf(tm.tool_call_id, sizeof(tm.tool_call_id), "%s", c->id);
          snprintf(tm.tool_name, sizeof(tm.tool_name), "%s", c->name);
          tm.content = (char *)"denied by user";
          cst_session_append(a->session, &tm);
          if (hooks && hooks->on_tool_event)
            hooks->on_tool_event("denied", c, detail, hooks->userdata);
          executed++;
          continue;
        }
      }

      if (hooks && hooks->on_tool_event)
        hooks->on_tool_event("run", c, NULL, hooks->userdata);
      cst_tool_result_t tr = {0};
      cst_tool_dispatch(a->cfg.workspace_root, c, &tr);
      char detail[128];
      snprintf(detail, sizeof(detail), "exit=%d bytes=%zu", tr.exit_code,
               tr.out_len);

      const char *body = tr.out ? tr.out : "";
      size_t blen = tr.out_len;
      int truncated = 0;
      if (blen > TOOL_OUT_CAP) {
        blen = TOOL_OUT_CAP;
        truncated = 1;
      }
      char hdr[256];
      snprintf(hdr, sizeof(hdr), "[tool %s id=%s exit=%d]", c->name, c->id,
               tr.exit_code);
      size_t clen = strlen(hdr) + 2 + blen + 32;
      char *combined = malloc(clen);
      if (combined) {
        if (truncated)
          snprintf(combined, clen, "%s\n%.*s\n...(truncated)", hdr, (int)blen,
                   body);
        else
          snprintf(combined, clen, "%s\n%.*s", hdr, (int)blen, body);
        cst_message_t tm = {0};
        tm.role = CST_ROLE_TOOL;
        snprintf(tm.tool_call_id, sizeof(tm.tool_call_id), "%s", c->id);
        snprintf(tm.tool_name, sizeof(tm.tool_name), "%s", c->name);
        tm.content = combined;
        /* Append before done hook so TUI can attach output immediately. */
        cst_session_append(a->session, &tm);
        free(combined);
      }
      if (hooks && hooks->on_tool_event)
        hooks->on_tool_event("done", c, detail, hooks->userdata);
      cst_tool_result_free(&tr);
      executed++;
    }

    sink_free(&sink);

    tool_rounds++;
    if (executed > 0)
      tools_ran = 1;

    /* Max tool rounds before forcing a text-only answer (coding needs >1). */
    if (tool_rounds >= 4)
      force_answer = 1;
    if (hooks && hooks->on_status) {
      if (force_answer)
        hooks->on_status("tools done — requesting final answer...",
                         hooks->userdata);
      else
        hooks->on_status("tool round done...", hooks->userdata);
    }
  }
  if (err)
    snprintf(err, err_sz, "max tool iterations");
  return -1;
}

static int agent_reopen_session(cst_agent_t *a, const char *path) {
  cst_session_t *ns = cst_session_open(path);
  if (!ns)
    return -1;
  cst_session_close(a->session);
  a->session = ns;
  snprintf(a->cfg.session_path, sizeof(a->cfg.session_path), "%s", path);
  if (cst_session_count(a->session) == 0) {
    cst_message_t sys = {0};
    sys.role = CST_ROLE_SYSTEM;
    sys.content = (char *)cst_agent_system_prompt();
    cst_session_append(a->session, &sys);
  }
  return 0;
}

int cst_agent_new_session(cst_agent_t *a, char *id_out, size_t id_sz) {
  if (!a)
    return -1;
  if (cst_agent_store_ensure(a->cfg.workspace_root) != 0)
    return -1;
  char id[128];
  if (cst_agent_store_new_id(id, sizeof(id)) != 0)
    return -1;
  char path[4096];
  if (cst_agent_store_path_for_id(a->cfg.workspace_root, id, path,
                                  sizeof(path)) != 0)
    return -1;
  if (agent_reopen_session(a, path) != 0)
    return -1;
  cst_agent_store_set_current(a->cfg.workspace_root, id);
  if (id_out && id_sz)
    snprintf(id_out, id_sz, "%s", id);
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
  /* Strip .jsonl for CURRENT id */
  char bare[128];
  snprintf(bare, sizeof(bare), "%s", id);
  size_t n = strlen(bare);
  if (n > 6 && strcmp(bare + n - 6, ".jsonl") == 0)
    bare[n - 6] = 0;
  cst_agent_store_set_current(a->cfg.workspace_root, bare);
  return 0;
}

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
} acc_t;

static void acc_feed(const char *data, size_t len, void *ud) {
  acc_t *a = ud;
  if (!data || !len)
    return;
  if (a->len + len + 1 > a->cap) {
    size_t nc = a->cap ? a->cap * 2 : 4096;
    while (nc < a->len + len + 1)
      nc *= 2;
    char *nb = realloc(a->buf, nc);
    if (!nb)
      return;
    a->buf = nb;
    a->cap = nc;
  }
  memcpy(a->buf + a->len, data, len);
  a->len += len;
  a->buf[a->len] = 0;
}

int cst_agent_compact(cst_agent_t *a, char *err, size_t err_sz) {
  if (err && err_sz)
    err[0] = 0;
  if (!a || !a->session)
    return -1;

  int n = cst_session_count(a->session);
  if (n <= 1) {
    if (err)
      snprintf(err, err_sz, "nothing to compact");
    return -1;
  }

  /* Build a compact request: system + one user blob of prior turns. */
  size_t blob_cap = 8192, blob_len = 0;
  char *blob = malloc(blob_cap);
  if (!blob)
    return -1;
  const char *hdr =
      "请将下列会话压缩为简洁中文摘要，保留：目标、关键路径、已做决策、"
      "未完成事项。不要调用工具，直接输出摘要正文。\n\n---\n";
  size_t hlen = strlen(hdr);
  memcpy(blob, hdr, hlen);
  blob_len = hlen;
  blob[blob_len] = 0;

  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(a->session, i);
    if (!m || m->role == CST_ROLE_SYSTEM)
      continue;
    const char *role = m->role == CST_ROLE_USER       ? "user"
                       : m->role == CST_ROLE_ASSISTANT ? "assistant"
                                                       : "tool";
    const char *c = m->content ? m->content : "";
    size_t cl = strlen(c);
    if (cl > 2000)
      cl = 2000;
    char line[128];
    int ln = snprintf(line, sizeof(line), "\n[%s]\n", role);
    while (blob_len + (size_t)ln + cl + 8 > blob_cap) {
      blob_cap *= 2;
      char *nb = realloc(blob, blob_cap);
      if (!nb) {
        free(blob);
        return -1;
      }
      blob = nb;
    }
    memcpy(blob + blob_len, line, (size_t)ln);
    blob_len += (size_t)ln;
    memcpy(blob + blob_len, c, cl);
    blob_len += cl;
    blob[blob_len] = 0;
    if (blob_len > 120000)
      break;
  }

  cst_message_t reqs[2];
  memset(reqs, 0, sizeof(reqs));
  reqs[0].role = CST_ROLE_SYSTEM;
  reqs[0].content = (char *)"You summarize coding-agent sessions. No tools.";
  reqs[1].role = CST_ROLE_USER;
  reqs[1].content = blob;

  acc_t acc = {0};
  cst_llm_request_t req = {0};
  req.api_base = a->cfg.api_base;
  req.api_key = a->cfg.api_key;
  req.model = a->cfg.model;
  req.msgs = reqs;
  req.nmsgs = 2;
  req.on_delta = acc_feed;
  req.userdata = &acc;

  char lerr[512];
  int rc = cst_llm_chat_stream(&req, lerr, sizeof(lerr));
  free(blob);
  if (rc != 0 || !acc.buf || acc.len == 0) {
    free(acc.buf);
    if (err)
      snprintf(err, err_sz, "compact llm: %s", lerr[0] ? lerr : "empty");
    return -1;
  }

  /* Strip <think>...</think> blocks from summary. */
  {
    char *src = acc.buf;
    char *dst = acc.buf;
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
    acc.len = (size_t)(dst - acc.buf);
    while (acc.len > 0 &&
           (acc.buf[acc.len - 1] == '\n' || acc.buf[acc.len - 1] == ' '))
      acc.buf[--acc.len] = 0;
  }
  if (acc.len < 8) {
    free(acc.buf);
    if (err)
      snprintf(err, err_sz, "compact produced empty summary");
    return -1;
  }

  cst_message_t keep[2];
  memset(keep, 0, sizeof(keep));
  keep[0].role = CST_ROLE_SYSTEM;
  keep[0].content = (char *)cst_agent_system_prompt();
  keep[1].role = CST_ROLE_USER;
  size_t slen = acc.len + 64;
  char *summary = malloc(slen);
  if (!summary) {
    free(acc.buf);
    return -1;
  }
  snprintf(summary, slen, "[会话已压缩 /compact]\n%s", acc.buf);
  free(acc.buf);
  keep[1].content = summary;

  if (cst_session_rewrite(a->session, keep, 2) != 0) {
    free(summary);
    if (err)
      snprintf(err, err_sz, "rewrite session failed");
    return -1;
  }
  free(summary);
  return 0;
}
