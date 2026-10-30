#include "ffi_bridge.h"

#include "cst_agent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const hermit_hooks_t *h;
} bridge_ud_t;

static void hook_assistant(const char *text, size_t len, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (b && b->h && b->h->on_assistant)
    b->h->on_assistant(text, len, b->h->ud);
}

static void hook_think(const char *text, size_t len, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (b && b->h && b->h->on_thought)
    b->h->on_thought(text, len, b->h->ud);
}

static void hook_tool(const char *phase, const ctl_tool_call_t *call,
                      const char *detail, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (!b || !b->h || !b->h->on_tool || !call)
    return;
  b->h->on_tool(phase ? phase : "", call->id, call->name,
                detail ? detail : "", b->h->ud);
}

static void hook_tool_result(const ctl_tool_call_t *call, const char *out,
                             size_t len, int exit_code, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (!b || !b->h || !b->h->on_tool_result || !call)
    return;
  b->h->on_tool_result(call->id, call->name, out ? out : "", len, exit_code,
                       b->h->ud);
}

static void hook_todo(const char *text, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (b && b->h && b->h->on_todo)
    b->h->on_todo(text ? text : "", b->h->ud);
}

static void hook_status(const char *msg, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (b && b->h && b->h->on_status)
    b->h->on_status(msg ? msg : "", b->h->ud);
}

static int hook_perm(const char *tool_name, const char *detail,
                     const char *preview, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (!b || !b->h || !b->h->on_perm)
    return CST_PERM_DENY;
  return b->h->on_perm(tool_name ? tool_name : "", detail ? detail : "",
                       preview, b->h->ud);
}

static int hook_ask(const char *question, const char *options, char *ans,
                    size_t ans_sz, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (!b || !b->h || !b->h->on_ask)
    return -1;
  return b->h->on_ask(question ? question : "", options ? options : "", ans,
                      ans_sz, b->h->ud);
}

static void hook_turn_begin(const char *user_text, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (b && b->h && b->h->on_turn_begin)
    b->h->on_turn_begin(user_text ? user_text : "", b->h->ud);
}

static void hook_turn_end(int rc, const char *err, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (b && b->h && b->h->on_turn_end)
    b->h->on_turn_end(rc, err, b->h->ud);
}

static void hook_error(const char *kind, const char *message, void *ud) {
  bridge_ud_t *b = (bridge_ud_t *)ud;
  if (b && b->h && b->h->on_error)
    b->h->on_error(kind ? kind : "", message ? message : "", b->h->ud);
}

void *hermit_agent_open(const char *workspace, const char *provider,
                        const char *model, const char *approval,
                        const char *api_key, const char *effort, char *err,
                        size_t err_sz) {
  if (err && err_sz)
    err[0] = '\0';
  if (!workspace || !workspace[0]) {
    if (err && err_sz)
      snprintf(err, err_sz, "workspace required");
    return NULL;
  }
  if (cst_agent_store_ensure(workspace) != 0) {
    if (err && err_sz)
      snprintf(err, err_sz, "store ensure failed");
    return NULL;
  }

  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", workspace);
  if (provider && provider[0])
    snprintf(cfg.provider, sizeof(cfg.provider), "%s", provider);
  else
    snprintf(cfg.provider, sizeof(cfg.provider), "%s", "deepseek");
  if (model && model[0])
    snprintf(cfg.model, sizeof(cfg.model), "%s", model);
  else
    snprintf(cfg.model, sizeof(cfg.model), "%s", "deepseek-flash");
  snprintf(cfg.mode, sizeof(cfg.mode), "%s", CST_DEFAULT_MODE);
  cfg.protocol = CST_PROTO_NATIVE_EOS;
  cfg.max_steps = CST_DEFAULT_MAX_STEPS;
  cfg.tool_out_cap = CST_DEFAULT_TOOL_OUT_CAP;
  cfg.approval = CST_DEFAULT_APPROVAL;
  if (approval && approval[0]) {
    int a = CST_DEFAULT_APPROVAL;
    if (cst_approval_parse(approval, &a) == 0)
      cfg.approval = a;
  }
  if (effort && effort[0] && cst_effort_valid(effort))
    snprintf(cfg.effort, sizeof(cfg.effort), "%s", effort);

  char id[64];
  if (cst_agent_store_resolve_default(cfg.workspace_root, cfg.session_path,
                                      sizeof(cfg.session_path), id,
                                      sizeof(id)) != 0) {
    if (cst_agent_store_new_id(id, sizeof(id)) != 0 ||
        cst_agent_store_path_for_id(cfg.workspace_root, id, cfg.session_path,
                                    sizeof(cfg.session_path)) != 0) {
      if (err && err_sz)
        snprintf(err, err_sz, "session path failed");
      return NULL;
    }
    cst_agent_store_set_current(cfg.workspace_root, id);
  }

  if (api_key && api_key[0]) {
    snprintf(cfg.api_key, sizeof(cfg.api_key), "%s", api_key);
  } else {
    char key[512];
    const char *from = NULL;
    if (cst_creds_resolve(cfg.provider, key, sizeof(key), &from) == 0)
      snprintf(cfg.api_key, sizeof(cfg.api_key), "%s", key);
  }

  cst_agent_t *a = cst_agent_create(&cfg);
  if (!a && err && err_sz)
    snprintf(err, err_sz, "cst_agent_create failed");
  return a;
}

void hermit_agent_close(void *agent) {
  if (agent)
    cst_agent_destroy((cst_agent_t *)agent);
}

int hermit_agent_turn(void *agent, const char *user_text,
                      const hermit_hooks_t *hooks, char *err, size_t err_sz) {
  if (!agent || !user_text)
    return -1;
  bridge_ud_t bud = {.h = hooks};
  cst_agent_hooks_t h;
  memset(&h, 0, sizeof(h));
  h.on_assistant_delta = hook_assistant;
  h.on_think_delta = hook_think;
  h.on_tool_event = hook_tool;
  h.on_tool_result = hook_tool_result;
  h.on_todo = hook_todo;
  h.on_status = hook_status;
  h.on_permission = hook_perm;
  h.on_ask_user = hook_ask;
  h.on_turn_begin = hook_turn_begin;
  h.on_turn_end = hook_turn_end;
  h.on_error = hook_error;
  h.userdata = &bud;
  return cst_agent_run_turn_ex((cst_agent_t *)agent, user_text, &h, err,
                               err_sz);
}

void hermit_agent_cancel(void *agent) {
  if (agent)
    cst_agent_request_cancel((cst_agent_t *)agent);
}

int hermit_agent_set_workspace(void *agent, const char *path, char *err,
                               size_t err_sz) {
  if (!agent || !path)
    return -1;
  return cst_agent_set_workspace((cst_agent_t *)agent, path, err, err_sz);
}

int hermit_agent_new_session(void *agent, char *id_out, size_t id_sz) {
  if (!agent)
    return -1;
  return cst_agent_new_session((cst_agent_t *)agent, id_out, id_sz);
}

int hermit_agent_switch_session(void *agent, const char *id) {
  if (!agent || !id)
    return -1;
  return cst_agent_switch_session((cst_agent_t *)agent, id);
}

int hermit_agent_session_id(void *agent, char *out, size_t out_sz) {
  if (!agent || !out || out_sz == 0)
    return -1;
  cst_agent_session_id((cst_agent_t *)agent, out, out_sz);
  return 0;
}

int hermit_agent_set_plan_mode(void *agent, int on) {
  if (!agent)
    return -1;
  cst_agent_config_t *cfg = cst_agent_config_mut((cst_agent_t *)agent);
  if (!cfg)
    return -1;
  cfg->plan_mode = on ? 1 : 0;
  return 0;
}

int hermit_agent_set_approval(void *agent, const char *approval) {
  if (!agent || !approval)
    return -1;
  cst_agent_config_t *cfg = cst_agent_config_mut((cst_agent_t *)agent);
  if (!cfg)
    return -1;
  int a = cfg->approval;
  if (cst_approval_parse(approval, &a) == 0)
    cfg->approval = a;
  return 0;
}

int hermit_agent_set_effort(void *agent, const char *effort) {
  if (!agent)
    return -1;
  cst_agent_config_t *cfg = cst_agent_config_mut((cst_agent_t *)agent);
  if (!cfg)
    return -1;
  if (!effort || !effort[0]) {
    cfg->effort[0] = '\0';
    return 0;
  }
  if (!cst_effort_valid(effort))
    return -1;
  snprintf(cfg->effort, sizeof(cfg->effort), "%s", effort);
  return 0;
}

int hermit_agent_attach_file(void *agent, const char *path, char *err,
                             size_t err_sz) {
  if (!agent || !path)
    return -1;
  return cst_agent_attach_file((cst_agent_t *)agent, path, err, err_sz);
}

void hermit_agent_pending_clear(void *agent) {
  if (agent)
    cst_agent_pending_clear((cst_agent_t *)agent);
}

int hermit_agent_compact(void *agent, char *err, size_t err_sz) {
  if (!agent)
    return -1;
  return cst_agent_compact((cst_agent_t *)agent, err, err_sz);
}

void hermit_agent_usage(void *agent, long *prompt, long *out_tokens,
                        double *cost, int *priced) {
  if (!agent)
    return;
  cst_usage_t s, t;
  memset(&s, 0, sizeof(s));
  memset(&t, 0, sizeof(t));
  cst_agent_usage((cst_agent_t *)agent, &s, &t);
  if (prompt)
    *prompt = s.prompt;
  if (out_tokens)
    *out_tokens = s.out;
  if (cost)
    *cost = s.cost;
  if (priced)
    *priced = s.priced;
}

static void json_escape_append(char **buf, size_t *len, size_t *cap,
                               const char *s) {
  if (!s)
    s = "";
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    char tmp[8];
    const char *chunk;
    size_t n;
    if (*p == '"' || *p == '\\') {
      tmp[0] = '\\';
      tmp[1] = (char)*p;
      tmp[2] = 0;
      chunk = tmp;
      n = 2;
    } else if (*p < 0x20) {
      n = (size_t)snprintf(tmp, sizeof(tmp), "\\u%04x", *p);
      chunk = tmp;
    } else {
      tmp[0] = (char)*p;
      tmp[1] = 0;
      chunk = tmp;
      n = 1;
    }
    if (*len + n + 1 >= *cap) {
      *cap = (*cap + n + 1) * 2;
      char *nb = (char *)realloc(*buf, *cap);
      if (!nb)
        return;
      *buf = nb;
    }
    memcpy(*buf + *len, chunk, n);
    *len += n;
    (*buf)[*len] = 0;
  }
}

static int hist_append_obj(char **buf, size_t *len, size_t *cap, int *first,
                           const char *head, const char *body) {
  if (!*first) {
    if (*len + 2 >= *cap) {
      *cap *= 2;
      char *nb = (char *)realloc(*buf, *cap);
      if (!nb)
        return -1;
      *buf = nb;
    }
    (*buf)[(*len)++] = ',';
    (*buf)[*len] = 0;
  }
  *first = 0;
  size_t hn = strlen(head);
  if (*len + hn + 8 >= *cap) {
    *cap = (*cap + hn) * 2;
    char *nb = (char *)realloc(*buf, *cap);
    if (!nb)
      return -1;
    *buf = nb;
  }
  memcpy(*buf + *len, head, hn);
  *len += hn;
  (*buf)[*len] = 0;
  json_escape_append(buf, len, cap, body ? body : "");
  if (*len + 3 >= *cap) {
    *cap *= 2;
    char *nb = (char *)realloc(*buf, *cap);
    if (!nb)
      return -1;
    *buf = nb;
  }
  (*buf)[(*len)++] = '"';
  (*buf)[(*len)++] = '}';
  (*buf)[*len] = 0;
  return 0;
}

char *hermit_agent_history_json(void *agent) {
  if (!agent)
    return NULL;
  cst_session_t *sess = cst_agent_session((cst_agent_t *)agent);
  if (!sess)
    return NULL;
  cst_session_lock(sess);
  int n = cst_session_count(sess);
  size_t cap = 4096, len = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) {
    cst_session_unlock(sess);
    return NULL;
  }
  buf[0] = '[';
  len = 1;
  int first = 1;
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(sess, i);
    if (!m)
      continue;
    if (m->role == CST_ROLE_SYSTEM)
      continue;
    char idbuf[64], head[288];
    snprintf(idbuf, sizeof(idbuf), "h%d", i);

    if (m->role == CST_ROLE_ASSISTANT && m->reasoning && m->reasoning[0]) {
      snprintf(head, sizeof(head),
               "{\"kind\":\"thought\",\"id\":\"%s-r\",\"text\":\"", idbuf);
      if (hist_append_obj(&buf, &len, &cap, &first, head, m->reasoning) != 0)
        break;
    }

    if (m->role == CST_ROLE_TOOL) {
      const char *tname =
          (m->tool_name[0] && !strpbrk(m->tool_name, "\\\"\n\r"))
              ? m->tool_name
              : "tool";
      snprintf(head, sizeof(head),
               "{\"kind\":\"tool\",\"id\":\"%s\",\"name\":\"%s\",\"status\":"
               "\"ok\",\"detail\":\"%s\",\"output\":\"",
               idbuf, tname, tname);
      if (hist_append_obj(&buf, &len, &cap, &first, head,
                          m->content ? m->content : "") != 0)
        break;
      continue;
    }

    if (m->role == CST_ROLE_USER) {
      if (!m->content || !m->content[0])
        continue;
      snprintf(head, sizeof(head),
               "{\"kind\":\"user\",\"id\":\"%s\",\"text\":\"", idbuf);
      if (hist_append_obj(&buf, &len, &cap, &first, head, m->content) != 0)
        break;
      continue;
    }

    if (m->role == CST_ROLE_ASSISTANT) {
      if (!m->content || !m->content[0])
        continue;
      snprintf(head, sizeof(head),
               "{\"kind\":\"assistant\",\"id\":\"%s\",\"text\":\"", idbuf);
      if (hist_append_obj(&buf, &len, &cap, &first, head, m->content) != 0)
        break;
    }
  }
  if (len + 2 >= cap) {
    char *nb = (char *)realloc(buf, len + 2);
    if (nb)
      buf = nb;
  }
  buf[len++] = ']';
  buf[len] = 0;
  cst_session_unlock(sess);
  return buf;
}

char *hermit_agent_todo(void *agent) {
  if (!agent)
    return NULL;
  const char *t = cst_agent_todo((cst_agent_t *)agent);
  if (!t || !t[0])
    return NULL;
  size_t n = strlen(t);
  char *out = (char *)malloc(n + 1);
  if (!out)
    return NULL;
  memcpy(out, t, n + 1);
  return out;
}

char *hermit_agent_export_md(void *agent, const char *title) {
  if (!agent)
    return NULL;
  cst_session_t *sess = cst_agent_session((cst_agent_t *)agent);
  if (!sess)
    return NULL;
  char sid[128];
  cst_agent_session_id((cst_agent_t *)agent, sid, sizeof(sid));
  const cst_agent_config_t *cfg = cst_agent_config((cst_agent_t *)agent);
  const char *model = cfg && cfg->model[0] ? cfg->model : "";
  return cst_session_export_md(sess, title ? title : "Session", sid, model);
}

int hermit_creds_has(const char *provider) {
  char key[512];
  const char *from = NULL;
  if (!provider || !provider[0])
    return 0;
  return cst_creds_resolve(provider, key, sizeof(key), &from) == 0 ? 1 : 0;
}

int hermit_store_list(const char *workspace, char ids[][128], int max_ids) {
  return cst_agent_store_list(workspace, ids, max_ids);
}

int hermit_store_info(const char *workspace, const char *id, char *title,
                      size_t title_sz, long long *mtime_ms) {
  cst_session_info_t info;
  memset(&info, 0, sizeof(info));
  if (cst_agent_store_info(workspace, id, &info) != 0)
    return -1;
  if (title && title_sz) {
    if (info.title[0])
      snprintf(title, title_sz, "%s", info.title);
    else if (info.first_user[0])
      snprintf(title, title_sz, "%s", info.first_user);
    else
      snprintf(title, title_sz, "%s", id);
  }
  /* cst_session_info_t.mtime is seconds since epoch (os_lstat); JS Date wants ms. */
  if (mtime_ms)
    *mtime_ms = info.mtime > 0 ? info.mtime * 1000LL : 0;
  return 0;
}

int hermit_store_title_set(const char *workspace, const char *id,
                           const char *title) {
  return cst_agent_store_title_set(workspace, id, title);
}

int hermit_store_delete(const char *workspace, const char *id) {
  return cst_agent_store_delete(workspace, id);
}

int hermit_creds_save(const char *provider, const char *key) {
  return cst_creds_save(provider, key);
}
