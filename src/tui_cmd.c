/* Slash commands and the "/" + "@" completion popup. Split out of tui.c so
 * the command surface can grow without touching the drawing code. */

#include "tui_internal.h"

#include "cJSON.h"
#include "cst_clipboard.h"
#include "cst_exa.h"
#include "cst_hermit_glyph.h"
#include "cst_ext.h"
#include "cst_forge.h"
#include "cst_modes.h"
#include "cst_pkg.h"
#include "cst_mcp.h"
#include "cst_models.h"
#include "cst_plugins.h"
#include "cst_provider_switch.h"
#include "cst_skills.h"
#include "cst_subagent.h"
#include "cst_runtime.h"
#include "cst_sandbox.h"
#include "cst_perms.h"
#include "cst_version.h"
#include "cst_attach.h"
#include "cst_tools.h"
#include "cst_parliament.h"
#include "cst_realm.h"
#include "cst_discover.h"
#include "cst_textsel.h"
#include "cst_slash_rule.h"
#include "cst_i18n.h"
#include "sashidown.h"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

/* --- slash commands ------------------------------------------------------- */

/* First-user dumps / JSON / ctl noise make a bad session chrome title. */
static int title_is_noisy(const char *s) {
  if (!s || !s[0])
    return 1;
  while (*s == ' ' || *s == '\t')
    s++;
  if (*s == '{' || *s == '[')
    return 1;
  if (!strncmp(s, "```", 3))
    return 1;
  if (strstr(s, "\"version\"") || strstr(s, "task controls") ||
      strstr(s, "\"revision\"") || strstr(s, "\"sequence\""))
    return 1;
  return 0;
}

/* One-line human summary into out; empty if nothing usable. */
static void title_summarize(char *out, size_t sz, const char *src) {
  out[0] = 0;
  if (!src || title_is_noisy(src))
    return;
  while (*src == ' ' || *src == '\t' || *src == '\n' || *src == '\r')
    src++;
  char buf[160];
  size_t o = 0;
  int sp = 0;
  for (const char *p = src; *p && *p != '\n' && *p != '\r' && o + 1 < sizeof(buf);
       p++) {
    unsigned char c = (unsigned char)*p;
    if (c == ' ' || c == '\t') {
      if (o == 0 || sp)
        continue;
      buf[o++] = ' ';
      sp = 1;
      continue;
    }
    sp = 0;
    buf[o++] = (char)c;
  }
  buf[o] = 0;
  if (!buf[0] || title_is_noisy(buf))
    return;
  size_t fit = utf8_fit_cols(buf, strlen(buf), 40);
  snprintf(out, sz, "%.*s", (int)fit, buf);
}

void refresh_title(tui_t *t) {
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  char sid[128];
  cst_agent_session_id(t->agent, sid, sizeof(sid));
  cst_session_info_t in;
  memset(&in, 0, sizeof(in));
  t->title[0] = 0;
  if (cfg)
    (void)cst_agent_store_info(cfg->workspace_root, sid, &in);
  if (in.title[0] && !title_is_noisy(in.title)) {
    size_t fit = utf8_fit_cols(in.title, strlen(in.title), 40);
    snprintf(t->title, sizeof(t->title), "%.*s", (int)fit, in.title);
  } else {
    title_summarize(t->title, sizeof(t->title), in.first_user);
  }
  if (!t->title[0])
    snprintf(t->title, sizeof(t->title), "%s", cst_tr(CST_STR_NEW_SESSION));
}

void refresh_todo(tui_t *t) {
  const char *td = cst_agent_todo(t->agent);
  tui_lock(t);
  free(t->todo);
  t->todo = td && td[0] ? xstrdup(td) : NULL;
  t->need_layout = 1;
  tui_unlock(t);
}

static void push_lines(tui_t *t, const char *prefix, const char *text) {
  for (const char *p = text; p && *p;) {
    const char *nl = strchr(p, '\n');
    int len = nl ? (int)(nl - p) : (int)strlen(p);
    push_system_line(t, "%s%.*s", prefix, len > 900 ? 900 : len, p);
    if (!nl)
      break;
    p = nl + 1;
  }
}

static void after_session_change(tui_t *t, const char *note) {
  reload_hist_from_session(t);
  refresh_title(t);
  refresh_todo(t);
  if (note)
    push_system_line(t, "%s", note);
  status_idle(t);
}


/* UI-facing descriptions for slash commands: slash_table() keeps its static
 * English text for non-UI callers, while /help, completion and Ctrl+P resolve
 * the active language through here. */
static const struct {
  const char *name;
  cst_str_t key;
} SLASH_DESC_KEYS[] = {
    {"help", CST_STR_SLASH_HELP},
    {"new", CST_STR_SLASH_NEW},
    {"session", CST_STR_SLASH_SESSION},
    {"rename", CST_STR_SLASH_RENAME},
    {"delete", CST_STR_SLASH_DELETE},
    {"model", CST_STR_SLASH_MODEL},
    {"provider", CST_STR_SLASH_PROVIDER},
    {"key", CST_STR_SLASH_KEY},
    {"exa", CST_STR_SLASH_EXA},
    {"effort", CST_STR_SLASH_EFFORT},
    {"protocol", CST_STR_SLASH_PROTOCOL},
    {"tools", CST_STR_SLASH_TOOLS},
    {"mode", CST_STR_SLASH_MODE},
    {"permissions", CST_STR_SLASH_PERMISSIONS},
    {"sandbox", CST_STR_SLASH_SANDBOX},
    {"approval", CST_STR_SLASH_APPROVAL},
    {"yolo", CST_STR_SLASH_YOLO},
    {"sidebar", CST_STR_SLASH_SIDEBAR},
    {"side-ask", CST_STR_SLASH_SIDE_ASK},
    {"motion", CST_STR_SLASH_MOTION},
    {"mouse", CST_STR_SLASH_MOUSE},
    {"max-steps", CST_STR_SLASH_MAX_STEPS},
    {"status", CST_STR_SLASH_STATUS},
    {"settings", CST_STR_SLASH_SETTINGS},
    {"realm", CST_STR_SLASH_REALM},
    {"cost", CST_STR_SLASH_COST},
    {"todo", CST_STR_SLASH_TODO},
    {"undo", CST_STR_SLASH_UNDO},
    {"retry", CST_STR_SLASH_RETRY},
    {"diff", CST_STR_SLASH_DIFF},
    {"compact", CST_STR_SLASH_COMPACT},
    {"export", CST_STR_SLASH_EXPORT},
    {"copy", CST_STR_SLASH_COPY},
    {"attach", CST_STR_SLASH_ATTACH},
    {"init", CST_STR_SLASH_INIT},
    {"details", CST_STR_SLASH_DETAILS},
    {"thinking", CST_STR_SLASH_THINKING},
    {"keys", CST_STR_SLASH_KEYS},
    {"skills", CST_STR_SLASH_SKILLS},
    {"plugins", CST_STR_SLASH_PLUGINS},
    {"packages", CST_STR_SLASH_PACKAGES},
    {"mcp", CST_STR_SLASH_MCP},
    {"agents", CST_STR_SLASH_AGENTS},
    {"task", CST_STR_SLASH_TASK},
    {"skill", CST_STR_SLASH_SKILL},
    {"web", CST_STR_SLASH_WEB},
    {"forge", CST_STR_SLASH_FORGE},
    {"lang", CST_STR_SLASH_LANG},
    {"quit", CST_STR_SLASH_QUIT},
};

const char *slash_desc_i18n(const char *name) {
  for (size_t i = 0; i < sizeof(SLASH_DESC_KEYS) / sizeof(SLASH_DESC_KEYS[0]); i++)
    if (strcmp(SLASH_DESC_KEYS[i].name, name) == 0)
      return cst_tr(SLASH_DESC_KEYS[i].key);
  return "";
}

/* Copy src into dst (cap bytes) without splitting a UTF-8 sequence. */
static void copy_utf8_bytes(char *dst, size_t cap, const char *src) {
  if (cap == 0)
    return;
  size_t n = src ? strlen(src) : 0;
  if (n >= cap)
    n = cap - 1;
  while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80)
    n--;
  /* If we cut at a lead byte whose sequence extends past n, drop the lead. */
  if (n > 0 && n < strlen(src)) {
    const unsigned char *p = (const unsigned char *)src;
    size_t i = 0;
    while (i < n) {
      size_t step = 1;
      if ((p[i] & 0x80) == 0)
        step = 1;
      else if ((p[i] & 0xE0) == 0xC0)
        step = 2;
      else if ((p[i] & 0xF0) == 0xE0)
        step = 3;
      else if ((p[i] & 0xF8) == 0xF0)
        step = 4;
      if (i + step > n) {
        n = i;
        break;
      }
      i += step;
    }
  }
  memcpy(dst, src ? src : "", n);
  dst[n] = 0;
}

static int label_is_machine_title(const char *s) {
  return !s || !s[0] || strncasecmp(s, "[session compacted", 18) == 0 ||
         strncasecmp(s, "[compacted", 10) == 0;
}

static void cmd_lang_apply(tui_t *t, const char *val);

static void cmd_help(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  int n;
  const slash_cmd_t *c = slash_table(&n);
  push_system_line(t, "");
  push_system_line(t, "%s", cst_tr(CST_STR_COMMANDS));
  for (int i = 0; i < n; i++) {
    char name[64];
    snprintf(name, sizeof(name), "/%s %s", c[i].name, c[i].args);
    char also[64] = "";
    if (c[i].aliases[0])
      snprintf(also, sizeof(also), "  (also: %s)", c[i].aliases);
    push_system_line(t, "  %-26s %s%s", name, slash_desc_i18n(c[i].name), also);
  }
  push_system_line(t, "%s", cst_tr(CST_STR_KEYS_HEADING));
  push_system_line(t, "%s", cst_tr(CST_STR_KEYS_HINT_1));
  push_system_line(t, "%s", cst_tr(CST_STR_KEYS_HINT_2));
  push_system_line(t, "%s", cst_tr(CST_STR_KEYS_HINT_3));
  push_system_line(t, "");
}

static void cmd_new(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  char id[128] = {0};
  if (cst_agent_new_session(t->agent, id, sizeof(id)) != 0) {
    push_system_line(t, "%s", "Error: failed to create session");
    return;
  }
  after_session_change(t, NULL); /* empty transcript → start screen */
}

static int session_labels(tui_t *t, char ids[][128], char labels[][128],
                          int max) {
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  int n = cst_agent_store_list(cfg->workspace_root, ids, max);
  for (int i = 0; i < n; i++) {
    cst_session_info_t in;
    char when[24] = "?";
    if (cst_agent_store_info(cfg->workspace_root, ids[i], &in) == 0) {
      time_t tt = (time_t)in.mtime;
      struct tm tm;
      os_localtime(&tt, &tm);
      strftime(when, sizeof(when), "%m-%d %H:%M", &tm);
      const char *src = !label_is_machine_title(in.title)
                            ? in.title
                            : !label_is_machine_title(in.first_user)
                                  ? in.first_user
                                  : cst_tr(CST_STR_NEW_SESSION);
      char src_fit[80];
      copy_utf8_bytes(src_fit, sizeof(src_fit), src);
      snprintf(labels[i], 128, "%s  %3d  %s", when, in.messages, src_fit);
    } else {
      snprintf(labels[i], 128, "%s", ids[i]);
    }
  }
  return n;
}


static void cmd_session(tui_t *t, char *arg, int *quit) {
  (void)quit;
  static char ids[64][128], labels[64][128];
  char chosen[128];
  if (arg && arg[0]) {
    snprintf(chosen, sizeof(chosen), "%s", arg);
  } else {
    int n = session_labels(t, ids, labels, 64);
    if (n <= 0) {
      push_system_line(t, "Sessions: (none)");
      return;
    }
    char cur[128];
    cst_agent_session_id(t->agent, cur, sizeof(cur));
    int cur_idx = 0;
    for (int i = 0; i < n; i++)
      if (strcmp(ids[i], cur) == 0)
        cur_idx = i;
    int pick = picker_run(t, "Session", labels, n, cur_idx);
    if (pick < 0)
      return;
    snprintf(chosen, sizeof(chosen), "%s", ids[pick]);
  }
  if (cst_agent_switch_session(t->agent, chosen) != 0) {
    push_system_line(t, "Error: cannot switch to session '%s'", chosen);
    return;
  }
  char note[192];
  snprintf(note, sizeof(note), "(switched to %s)", chosen);
  after_session_change(t, note);
}

static void cmd_rename(tui_t *t, char *arg, int *quit) {
  (void)quit;
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  char sid[128];
  cst_agent_session_id(t->agent, sid, sizeof(sid));
  if (cst_agent_store_title_set(cfg->workspace_root, sid, arg) != 0) {
    push_system_line(t, "Error: cannot set the title");
    return;
  }
  refresh_title(t);
  push_system_line(t, arg && arg[0] ? "(session renamed to \"%s\")"
                                    : "(session title cleared%s)",
                   arg ? arg : "");
}

static void cmd_delete(tui_t *t, char *arg, int *quit) {
  (void)quit;
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  static char ids[64][128], labels[64][128];
  char victim[128];
  if (arg && arg[0]) {
    snprintf(victim, sizeof(victim), "%s", arg);
  } else {
    int n = session_labels(t, ids, labels, 64);
    if (n <= 0)
      return;
    int pick = picker_run(t, "Delete which session?", labels, n, 0);
    if (pick < 0)
      return;
    snprintf(victim, sizeof(victim), "%s", ids[pick]);
  }
  char confirm[2][128];
  snprintf(confirm[0], 128, "No, keep it");
  snprintf(confirm[1], 128, "Yes, delete %.100s", victim);
  if (picker_run(t, "Delete session permanently?", confirm, 2, 0) != 1)
    return;
  char cur[128];
  cst_agent_session_id(t->agent, cur, sizeof(cur));
  int was_current = strcmp(cur, victim) == 0;
  if (was_current) {
    char id[128];
    if (cst_agent_new_session(t->agent, id, sizeof(id)) != 0) {
      push_system_line(t, "Error: cannot open a new session first");
      return;
    }
  }
  if (cst_agent_store_delete(cfg->workspace_root, victim) != 0)
    push_system_line(t, "Error: cannot delete %s", victim);
  if (was_current)
    after_session_change(t, NULL);
  push_system_line(t, "(deleted session %s)", victim);
}

/* "name   1M · vision  (api)" for the /model picker. */
static void model_label(const char *provider, const char *name, int api,
                        char *out, size_t n) {
  cst_model_info_t mi;
  cst_model_info(provider, name, &mi);
  char tag[40];
  cst_model_info_label(&mi, tag, sizeof(tag));
  snprintf(out, n, "%-40.72s %.32s%s", name, tag, api ? "  (api)" : "");
}

static void cmd_model(tui_t *t, char *arg, int *quit) {
  (void)quit;
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  if (!arg || !arg[0]) {
    static char names[AM_MAX + 32][128], labels[AM_MAX + 32][128];
    int na = am_models(cfg->provider, names, AM_MAX);
    if (na < 0 && cfg->api_key[0]) {
      set_status(t, "fetching the model list…");
      draw_status_f(t);
      char err[256];
      na = cst_ps_fetch(cfg->provider, cfg->api_base, cfg->api_key, names,
                        AM_MAX, err, sizeof(err));
      pthread_mutex_lock(&g_am_mu);
      snprintf(g_am.provider, sizeof(g_am.provider), "%s", cfg->provider);
      pthread_mutex_unlock(&g_am_mu);
      am_store(cfg->provider, na, names, err);
      if (na < 0)
        set_status(t, err);
      else
        status_idle(t);
    }
    if (strcmp(cfg->provider, "workbuddy") == 0 && cfg->api_key[0]) {
      /* Probe first for WorkBuddy; on failure keep cached/built-in entries. */
      char err[256];
      char got[AM_MAX][128];
      int r = cst_ps_fetch(cfg->provider, cfg->api_base, cfg->api_key, got,
                           AM_MAX, err, sizeof(err));
      if (r > 0) {
        memcpy(names, got, (size_t)r * sizeof(names[0]));
        na = r;
        am_store(cfg->provider, na, names, "");
      } else if (na < 0 && cfg->model[0]) {
        am_store(cfg->provider, -1, NULL, err);
      }
    }
    if (na < 0)
      na = 0;
    for (int i = 0; i < na; i++)
      model_label(cfg->provider, names[i], 1, labels[i], 128);
    char builtin[128][128];
    int nb = 0;
    if (!(na > 0 && strcmp(cfg->provider, "workbuddy") == 0))
      nb = cst_models_list(cfg->model, builtin, 128);
    int n = na;
    for (int i = 0; i < nb && n < AM_MAX + 32; i++) {
      int dup = 0;
      for (int k = 0; k < na && !dup; k++)
        dup = strcmp(names[k], builtin[i]) == 0;
      if (dup)
        continue;
      memcpy(names[n], builtin[i], 128);
      model_label(cfg->provider, builtin[i], 0, labels[n], 128);
      n++;
    }
    int cur_idx = -1;
    for (int i = 0; i < n; i++)
      if (strcmp(names[i], cfg->model) == 0)
        cur_idx = i;
    int pick = picker_run(t, "Model", labels, n, cur_idx);
    if (pick < 0)
      return;
    snprintf(cfg->model, sizeof(cfg->model), "%s", names[pick]);
  } else {
    snprintf(cfg->model, sizeof(cfg->model), "%.127s", arg);
  }
  cst_settings_remember(cfg);
  cst_model_info_t mi;
  cst_model_info(cfg->provider, cfg->model, &mi);
  push_system_line(t, "(model → %s, context %ld tokens%s)", cfg->model,
                   mi.context,
                   mi.vision == 1   ? ", takes images"
                   : mi.vision == 0 ? ", text only"
                                    : "");
}

static void cmd_key(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  char key[512];
  if (obtain_key(t, cfg->provider, key, sizeof(key), 1) != 0) {
    push_system_line(t, "(API key unchanged)");
    return;
  }
  snprintf(cfg->api_key, sizeof(cfg->api_key), "%s", key);
  memset(key, 0, sizeof(key));
}

/* Verify, then persist, an Exa key. On failure *err says why (no key in it). */
static int exa_store(tui_t *t, char *key, char *err, size_t err_sz) {
  set_status(t, "testing the exa key…");
  draw_status_f(t);
  int rc = cst_exa_verify(key, err, err_sz);
  if (rc == 0 && cst_exa_save_key(key) != 0)
    snprintf(err, err_sz, "could not write the credentials file");
  memset(key, 0, strlen(key));
  set_status(t, "");
  return rc;
}

/* /exa — the neural search key. It is not a chat provider: it belongs to the
 * web_search tool, survives /provider switches, and lives in the same
 * credentials file as the provider keys. */
static void cmd_exa(tui_t *t, char *arg, int *quit) {
  (void)quit;
  char verb[16] = "";
  if (arg && arg[0])
    sscanf(arg, "%15s", verb);
  char key[512];
  const char *from = NULL;
  int have = cst_exa_key(key, sizeof(key), &from) == 0;
  char err[256];
  err[0] = 0;

  if (!verb[0] || strcmp(verb, "status") == 0) {
    if (have) {
      /* Never echo the key: its length and origin are enough to recognise it. */
      push_system_line(t, "Exa search: configured (%zu chars, %s) — "
                          "web_search uses it before any provider API",
                       strlen(key), from ? from : "saved");
      push_system_line(t, "  /exa set  replace the key · /exa test  try one "
                          "query · /exa clear  forget it");
    } else {
      push_system_line(t, "Exa search: not configured — web_search falls back "
                          "to the Kimi or DeepSeek provider's own search");
      push_system_line(t, "  /exa set  paste an Exa key "
                          "(https://dashboard.exa.ai/api-keys)");
    }
    memset(key, 0, sizeof(key));
    return;
  }

  if (strcmp(verb, "clear") == 0 || strcmp(verb, "off") == 0) {
    memset(key, 0, sizeof(key));
    if (cst_exa_clear_key() != 0) {
      push_system_line(t, "(could not rewrite the credentials file)");
      return;
    }
    push_system_line(t, "(exa key removed; EXA_API_KEY in the environment, if "
                        "set, still applies)");
    return;
  }

  if (strcmp(verb, "test") == 0) {
    if (!have) {
      push_system_line(t, "(no exa key: /exa set first)");
      return;
    }
    set_status(t, "testing the exa key…");
    draw_status_f(t);
    int rc = cst_exa_verify(key, err, sizeof(err));
    memset(key, 0, sizeof(key));
    set_status(t, "");
    if (rc == 0)
      push_system_line(t, "(exa answered: the key works)");
    else
      push_system_line(t, "(exa rejected the request: %s)", err);
    return;
  }

  if (strcmp(verb, "set") == 0 || strcmp(verb, "key") == 0) {
    char dir[512] = "the config directory";
    os_config_dir(dir, sizeof(dir));
    char hint[700];
    snprintf(hint, sizeof(hint),
             "dashboard.exa.ai/api-keys · saved to %.400s/credentials (only "
             "you can read it) · used by web_search",
             dir);
    if (secret_input_run(t, "Exa API key", hint, key, sizeof(key)) != 0) {
      push_system_line(t, "(exa key unchanged)");
      return;
    }
  } else if (arg && arg[0] && strstr(arg, verb) == arg) {
    /* "/exa <key>" with no verb: the argument is the key itself. */
    snprintf(key, sizeof(key), "%s", arg);
  } else {
    push_system_line(t, "Usage: /exa [status | set | test | clear]");
    return;
  }

  if (exa_store(t, key, err, sizeof(err)) != 0) {
    push_system_line(t, "(exa rejected that key: %s)", err);
    return;
  }
  push_system_line(t, "(exa key saved and verified: web_search now uses Exa)");
  push_system_line(t, "  the tool description already tells the model when to "
                      "search; /tools off web_search disables it");
}

static void cmd_effort(tui_t *t, char *arg, int *quit) {
  (void)quit;
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  static const char *const names[] = {"none", "low", "medium", "high", "xhigh",
                                      "max"};
  static const char *const desc[] = {
      "no thinking (fastest; the only level some tools accept)",
      "quick answers, little thinking",
      "balanced (default)",
      "thinks longer on hard problems",
      "the deepest level before max",
      "maximum thinking, slowest"};
  const char *want = NULL;
  if (arg && arg[0]) {
    if (!cst_effort_valid(arg)) {
      push_system_line(t,
                       "Unknown effort '%s' (none low medium high xhigh max)",
                       arg);
      return;
    }
    want = arg;
  } else {
    char items[6][128];
    int cur_idx = 2;
    for (int i = 0; i < 6; i++) {
      snprintf(items[i], 128, "%-7s %s", names[i], desc[i]);
      if (strcmp(names[i], cfg->effort) == 0)
        cur_idx = i;
    }
    int pick = picker_run(t, "Reasoning effort", items, 6, cur_idx);
    if (pick < 0)
      return;
    want = names[pick];
  }
  snprintf(cfg->effort, sizeof(cfg->effort), "%s", want);
  cst_settings_remember(cfg);
  if (cst_effort_wire(cfg->provider, cfg->model, cfg->effort))
    push_system_line(t, "(effort → %s)", cfg->effort);
  else
    push_system_line(t, "(effort → %s; %s/%s does not take an effort "
                        "setting, it applies to DeepSeek and OpenAI "
                        "reasoning models)",
                     cfg->effort, cfg->provider, cfg->model);
}

static void cmd_mode(tui_t *t, char *arg, int *quit) {
  (void)quit;
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  int nm = cst_modes_count();
  if (nm > CST_MODES_MAX)
    nm = CST_MODES_MAX;
  const char *want = NULL;
  if (arg && arg[0]) {
    if (!cst_mode_valid(arg)) {
      char avail[256] = "";
      for (int i = 0; i < nm; i++) {
        const cst_mode_info_t *mi = cst_modes_at(i);
        if (!mi)
          continue;
        size_t l = strlen(avail);
        snprintf(avail + l, sizeof(avail) - l, "%s%s", l ? " | " : "", mi->id);
      }
      push_system_line(t, "Unknown mode '%s' (%s)", arg, avail);
      return;
    }
    want = arg;
  } else {
    static char items[CST_MODES_MAX][128];
    static char ids[CST_MODES_MAX][64];
    int cur_idx = 0;
    for (int i = 0; i < nm; i++) {
      const cst_mode_info_t *mi = cst_modes_at(i);
      if (!mi)
        continue;
      snprintf(ids[i], sizeof(ids[i]), "%s", mi->id);
      snprintf(items[i], sizeof(items[i]), "%-10.10s %.100s",
               mi->label[0] ? mi->label : mi->id,
               mi->desc[0] ? mi->desc : "");
      if (strcmp(mi->id, cst_mode_name(cfg->mode)) == 0)
        cur_idx = i;
    }
    int pick = picker_run(t, "Working mode", items, nm, cur_idx);
    if (pick < 0)
      return;
    snprintf(items[0], sizeof(items[0]), "%s", ids[pick]);
    want = ids[pick];
  }
  snprintf(cfg->mode, sizeof(cfg->mode), "%s", want);
  cst_settings_remember_mode(cfg->mode);
  /* Mid-task switches rewrite principles + workflow (and can reshuffle which
   * guidance the model sees) on the next turn — prefer a fresh /new session
   * when the work shape changes, rather than flipping /mode mid-debug. */
  push_system_line(t,
                   "(mode → %s; system prompt rewritten next turn — mid-task "
                   "/mode switches scramble tools/principles; prefer /new "
                   "when the work shape changes)",
                   cfg->mode);
}

void cmd_provider(tui_t *t, char *arg, int *quit) {
  (void)quit;
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  const cst_provider_t *p = NULL;
  if (arg && arg[0]) {
    p = cst_provider_find(arg);
    if (!p) {
      push_system_line(t, "Unknown provider '%s'", arg);
      return;
    }
  } else {
    int n = cst_provider_count();
    char items[32][128];
    int cur_idx = 0;
    for (int i = 0; i < n && i < 32; i++) {
      const cst_provider_t *q = cst_provider_at(i);
      snprintf(items[i], 128, "%-11.24s %.48s  (%.24s%s)", q->name,
               q->api_base, q->model[0] ? q->model : "models from API",
               strcmp(cst_provider_source(q), "user") == 0
                   ? " · user override"
                   : "");
      if (strcmp(q->name, cfg->provider) == 0)
        cur_idx = i;
    }
    int pick = picker_run(t, "Provider", items, n < 32 ? n : 32, cur_idx);
    if (pick < 0)
      return;
    p = cst_provider_at(pick);
  }
  char key[512];
  if (obtain_key(t, p->name, key, sizeof(key), 0) != 0) {
    push_system_line(t, "(provider unchanged: %s needs an API key)", p->name);
    return;
  }
  cst_ps_apply_provider(cfg, p, key);
  memset(key, 0, sizeof(key));
  push_system_line(t, "(provider → %s · %s · model %s)", p->name, p->api_base,
                   cfg->model);
  if (am_models(p->name, NULL, 0) < 0)
    start_probe(t);
  else
    am_check_model(t);
}

static void cmd_protocol(tui_t *t, char *arg, int *quit) {
  (void)quit;
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  cst_protocol_t p = cfg->protocol;
  if (arg && arg[0]) {
    if (cst_protocol_parse(arg, &p) != 0) {
      push_system_line(t, "Unknown protocol '%s' (native-eos native-inc ctl "
                          "ctl-heredoc xml)", arg);
      return;
    }
  } else {
    static const cst_protocol_t all[] = {CST_PROTO_NATIVE_EOS,
                                         CST_PROTO_NATIVE_INC, CST_PROTO_CTL,
                                         CST_PROTO_CTL_HEREDOC, CST_PROTO_XML};
    char names[5][128];
    int cur_idx = 0;
    for (int i = 0; i < 5; i++) {
      snprintf(names[i], sizeof(names[i]), "%s", cst_protocol_name(all[i]));
      if (all[i] == cfg->protocol)
        cur_idx = i;
    }
    int pick = picker_run(t, "Protocol", names, 5, cur_idx);
    if (pick < 0)
      return;
    p = all[pick];
  }
  cfg->protocol = p;
  push_system_line(t, "(protocol → %s)", cst_protocol_name(p));
}

static void cmd_tools(tui_t *t, char *arg, int *quit) {
  (void)quit;
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  if (arg && arg[0]) {
    char verb[16] = "", name[64] = "";
    sscanf(arg, "%15s %63s", verb, name);
    int prof;
    if (cst_tool_profile_parse(verb, &prof) == 0) {
      cfg->tool_profile = prof;
      push_system_line(t, "(tool profile → %s)", cst_tool_profile_name(prof));
    } else if ((strcmp(verb, "on") == 0 || strcmp(verb, "off") == 0) &&
               name[0]) {
      if (cst_tool_index(name) < 0) {
        push_system_line(t, "Unknown tool '%s'", name);
        return;
      }
      cst_tool_set_disabled(cfg, name, verb[1] != 'n');
      push_system_line(t, "(%s %s)", name, verb);
    } else {
      push_system_line(t, "Usage: /tools [on NAME | off NAME | default | "
                          "minimal]");
      return;
    }
  }
  static const char *const perm_names[] = {"read", "write", "shell",
                                           "net",  "ask",   "meta"};
  push_system_line(t, "Tools (profile %s):",
                   cst_tool_profile_name(cfg->tool_profile));
  for (int i = 0; i < cst_tool_count(); i++) {
    const cst_tool_def_t *d = cst_tool_at(i);
    int on = cst_tool_active(cfg, d);
    const char *desc = d->desc ? d->desc : "";
    int dl = (int)strcspn(desc, ".\n");
    push_system_line(t, "  %s %-12s %-5s %.*s%s%s%s", on ? "[x]" : "[ ]",
                     d->name, (int)d->perm < 6 ? perm_names[d->perm] : "?",
                     dl > 70 ? 70 : dl, desc, d->owner ? "  (" : "",
                     d->owner ? d->owner : "", d->owner ? ")" : "");
  }
}

static void cmd_sandbox(tui_t *t, char *arg, int *quit) {
  (void)quit;
  if (arg && strcmp(arg, "reset-labels") == 0) {
    char *rep = NULL;
    int n = cst_sandbox_reset_labels(&rep);
    if (rep && rep[0])
      push_lines(t, "  ", rep);
    push_system_line(t, n < 0   ? "(some labels could not be restored; "
                                  "they stay listed)"
                        : n == 0 ? "(no labeled directories)"
                                 : "(labels restored)");
    free(rep);
    return;
  }
  int sk = cst_sandbox_probe();
  push_system_line(t, "Shell sandbox: %s",
                   sk == CST_SANDBOX_NONE ? "none (rule-based approval)"
                                          : cst_sandbox_name(sk));
  char *l = cst_sandbox_labels();
  if (l) {
    push_system_line(t, "Labeled Low integrity (writable by sandboxed "
                        "commands):");
    push_lines(t, "  ", l);
    push_system_line(t, "/sandbox reset-labels restores their old labels");
    free(l);
  }
}

static void cmd_permissions(tui_t *t, char *arg, int *quit) {
  (void)quit;
  cst_perms_t *p = cst_agent_perms(t->agent);
  if (arg && strcmp(arg, "reset") == 0) {
    cst_perms_reset(p);
    push_system_line(t, "(saved permission rules cleared)");
    return;
  }
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  push_system_line(t, "Confirmation: shell %s · write %s · net %s%s",
                   cfg->confirm_shell ? "ask" : "auto",
                   cfg->confirm_write ? "ask" : "auto",
                   cfg->confirm_net ? "ask" : "auto",
                   cfg->auto_approve ? " · YOLO (everything auto)" : "");
  char *d = cst_perms_describe(p);
  push_lines(t, "  ", d ? d : "(no saved rules)");
  free(d);
  push_system_line(t, "  saved in .agent/permissions.json · /permissions reset");
}

void set_approval(tui_t *t, int a) {
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  cfg->approval = a;
  cfg->auto_approve = a == CST_APPROVAL_YOLO;
  if (a != CST_APPROVAL_YOLO) /* YOLO lasts for this session only */
    cst_settings_remember_approval(a);
}

static const char *approval_help(int a) {
  switch (a) {
  case CST_APPROVAL_YOLO:
    return "shell, writes and web run without asking";
  case CST_APPROVAL_AUTO:
    return "edits run, shell runs in the sandbox or by safe rules, else asks";
  default:
    return "shell, writes and web ask first";
  }
}

static void cmd_yolo(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  int on = approval_mode(t) != CST_APPROVAL_YOLO;
  set_approval(t, on ? CST_APPROVAL_YOLO : CST_DEFAULT_APPROVAL);
  push_system_line(t, "(approval %s: %s)", cst_approval_name(approval_mode(t)),
                   approval_help(approval_mode(t)));
}

static void cmd_approval(tui_t *t, char *arg, int *quit) {
  (void)quit;
  int a;
  if (arg && arg[0]) {
    if (cst_approval_parse(arg, &a) != 0) {
      push_system_line(t, "Usage: /approval ask|auto|yolo");
      return;
    }
    set_approval(t, a);
  }
  a = approval_mode(t);
  char label[64];
  approval_label(t, label, sizeof(label));
  push_system_line(t, "(approval %s: %s)", label, approval_help(a));
}

static void cmd_sidebar(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  t->show_side = !t->show_side;
  t->need_layout = 1;
  if (t->show_side && t->cols < 110)
    push_system_line(t, "(the Seat Deck shows when the terminal is at least "
                        "110 columns wide)");
}

static void cmd_side_ask(tui_t *t, char *arg, int *quit) {
  (void)quit;
  while (arg && (*arg == ' ' || *arg == '\t'))
    arg++;
  if (arg && (!strcasecmp(arg, "off") || !strcasecmp(arg, "close"))) {
    if (t->show_side_ask)
      tui_side_ask_toggle(t);
    else
      set_status(t, "旁问未打开");
    return;
  }
  if (arg && !strcasecmp(arg, "inject")) {
    tui_side_ask_inject(t);
    return;
  }
  if (arg && (!strcasecmp(arg, "on") || !strcasecmp(arg, "open"))) {
    if (!t->show_side_ask)
      tui_side_ask_toggle(t);
    else {
      t->side_focus = 1;
      set_status(t, "旁问已打开");
    }
    return;
  }
  if (arg && arg[0]) {
    /* /side-ask <question> — open + send */
    if (!t->show_side_ask)
      tui_side_ask_toggle(t);
    if (!t->show_side_ask)
      return;
    size_t n = strlen(arg);
    if (n >= INPUT_CAP)
      n = INPUT_CAP - 1;
    memcpy(t->ask_inbuf, arg, n);
    t->ask_inbuf[n] = 0;
    t->ask_in_len = t->ask_cur = n;
    t->side_focus = 1;
    (void)tui_side_ask_submit(t);
    return;
  }
  tui_side_ask_toggle(t);
}

static void cmd_motion(tui_t *t, char *arg, int *quit) {
  (void)quit;
  if (arg && arg[0]) {
    if (!strcasecmp(arg, "on") || !strcmp(arg, "1"))
      t->motion_on = 1;
    else if (!strcasecmp(arg, "off") || !strcmp(arg, "0"))
      t->motion_on = 0;
    else {
      push_system_line(t, "Usage: /motion [on|off]");
      return;
    }
  } else {
    t->motion_on = !t->motion_on;
  }
  push_system_line(t, t->motion_on ? "(Seat Deck motion on)"
                                   : "(Seat Deck motion off)");
}

static void cmd_mouse(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  t->mouse_on = !t->mouse_on;
  apply_mouse(t);
  push_system_line(t, t->mouse_on
                          ? "(mouse on · drag selects and copies (OSC 52) · "
                            "Shift+drag uses the terminal's own selection)"
                          : "(mouse off · the terminal selects text)");
}

static void cmd_max_steps(tui_t *t, char *arg, int *quit) {
  (void)quit;
  cst_agent_config_t *cfg = cst_agent_config_mut(t->agent);
  if (arg && atoi(arg) > 0)
    cfg->max_steps = atoi(arg);
  push_system_line(t, "(max steps per turn: %d)", cfg->max_steps);
}

static void cmd_realm(tui_t *t, char *arg, int *quit) {
  (void)quit;
  const char *sub = arg && arg[0] ? arg : "status";
  if (!strcmp(sub, "status") || !strcmp(sub, "show")) {
    char *pst = cst_parliament_status_text();
    if (pst && pst[0]) {
      push_system_line(t, "Realm / Parliament:");
      char *p = pst;
      while (*p) {
        char *nl = strchr(p, '\n');
        if (nl)
          *nl = 0;
        if (p[0])
          push_system_line(t, "  %s", p);
        if (!nl)
          break;
        p = nl + 1;
      }
    } else {
      push_system_line(t, "(no realm status)");
    }
    free(pst);
    if (!cst_parliament_is_active())
      push_system_line(t, "(solo mode: local task/worker tools on; set "
                          "CST_COLLABORATION=parliament or /realm login to "
                          "join a parliament)");
    return;
  }
  if (!strcmp(sub, "stop")) {
    if (cst_parliament_daemon_stop() != 0)
      push_system_line(t, "Error: could not stop parliament service");
    else
      push_system_line(t, "(parliament service stopped)");
    return;
  }
  if (!strncmp(sub, "login", 5)) {
    char dir[OS_PATH_MAX];
    if (cst_realm_dir(dir, sizeof(dir)) != 0 ||
        !cst_realm_is_password_mode(dir)) {
      push_system_line(t, "No password Realm yet. Outside TUI run:");
      push_system_line(t, "  hermit --realm-password-init");
      return;
    }
    char pw[256];
    if (secret_input_run(t, "Realm password",
                         "Unlocks this device as chair; starts the service",
                         pw, sizeof(pw)) != 0) {
      push_system_line(t, "(login cancelled)");
      return;
    }
    char iidbuf[64];
    cst_parliament_default_instance(iidbuf, sizeof(iidbuf));
    const char *iid = iidbuf;
    char err[256];
    char *hand = cst_parliament_login(pw, iid, NULL, err, sizeof(err));
    if (!hand) {
      memset(pw, 0, sizeof(pw));
      push_system_line(t, "Login failed: %s", err[0] ? err : "unknown");
      return;
    }
    /* Show a short summary, not the full handover blob. */
    push_system_line(t, "(logged in as chair %s)", iid);
    if (strstr(hand, "handover_from=") &&
        !strstr(hand, "handover_from=\n") &&
        !strstr(hand, "handover_from=\r"))
      push_system_line(t, "(took chair from previous device)");
    free(hand);
    {
      char serr[256];
      if (cst_parliament_daemon_start(pw, iid, 9100, serr, sizeof(serr)) != 0)
        push_system_line(t, "warning: service: %s",
                         serr[0] ? serr : "start failed");
      else if (cst_parliament_daemon_running())
        push_system_line(t, "(parliament service running)");
    }
    memset(pw, 0, sizeof(pw));
    return;
  }
  if (!strcmp(sub, "join")) {
    if (cst_parliament_session_ok(NULL, 0)) {
      push_system_line(t, "(already seated; /realm status)");
      return;
    }
    char pw[256];
    if (secret_input_run(t, "Realm password",
                         "Join as a peer seat without stealing the chair",
                         pw, sizeof(pw)) != 0) {
      push_system_line(t, "(join cancelled)");
      return;
    }
    char iidbuf[64];
    cst_parliament_default_instance(iidbuf, sizeof(iidbuf));
    char err[256];
    char *hand =
        cst_parliament_seat_join(pw, iidbuf, NULL, err, sizeof(err));
    if (!hand) {
      memset(pw, 0, sizeof(pw));
      push_system_line(t, "Join failed: %s", err[0] ? err : "unknown");
      return;
    }
    const char *role = strstr(hand, "role=chair") ? "chair" : "member";
    push_system_line(t, "(joined as %s seat %s)", role, iidbuf);
    free(hand);
    {
      char serr[256];
      if (cst_parliament_daemon_start(pw, iidbuf, 9100, serr, sizeof(serr)) != 0)
        push_system_line(t, "warning: service: %s",
                         serr[0] ? serr : "start failed");
      else if (cst_parliament_daemon_running())
        push_system_line(t, "(parliament service running)");
    }
    memset(pw, 0, sizeof(pw));
    return;
  }
  push_system_line(t, "Usage: /realm [status|login|join|stop]");
}

/* Unified run-settings entry — cheap hub over existing slash commands so
 * users need not memorize /model /mode /approval /sandbox … separately. */
static void cmd_settings(tui_t *t, char *arg, int *quit) {
  (void)arg;
  enum {
    S_MODEL = 0,
    S_PROVIDER,
    S_KEY,
    S_MODE,
    S_EFFORT,
    S_APPROVAL,
    S_SANDBOX,
    S_PROTOCOL,
    S_TOOLS,
    S_THINKING,
    S_MAX_STEPS,
    S_LANG,
    S_STATUS,
    S_N
  };
  static const char *const names[S_N] = {
      "model",     "provider", "key",      "mode",     "effort",
      "approval",  "sandbox",  "protocol", "tools",    "thinking",
      "max-steps", "lang",     "status"};
  static const cst_str_t label_keys[S_N] = {
      CST_STR_SETTINGS_MODEL,   CST_STR_SETTINGS_PROVIDER,
      CST_STR_SETTINGS_KEY,     CST_STR_SETTINGS_MODE,
      CST_STR_SETTINGS_EFFORT,  CST_STR_SETTINGS_APPROVAL,
      CST_STR_SETTINGS_SANDBOX, CST_STR_SETTINGS_PROTOCOL,
      CST_STR_SETTINGS_TOOLS,   CST_STR_SETTINGS_THINKING,
      CST_STR_SETTINGS_MAX_STEPS, CST_STR_SETTINGS_LANG,
      CST_STR_SETTINGS_STATUS};
  char items[S_N][128];
  for (int i = 0; i < S_N; i++) {
    const char *desc = cst_tr(label_keys[i]);
    snprintf(items[i], 128, "%-10s  %s", names[i], desc);
  }
  int pick = picker_run(t, cst_tr(CST_STR_SETTINGS_TITLE), items, S_N, 0);
  if (pick < 0)
    return;
  char line[64];
  snprintf(line, sizeof(line), "/%s", names[pick]);
  handle_slash(t, line, quit);
}

static void cmd_status(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  char sid[128];
  cst_agent_session_id(t->agent, sid, sizeof(sid));
  long win = cst_model_context_tokens(cfg->model);
  long used = cst_agent_last_prompt_tokens(t->agent);
  cst_session_t *s = cst_agent_session(t->agent);
  int nmsg = 0;
  if (s) {
    cst_session_lock(s);
    nmsg = cst_session_count(s);
    cst_session_unlock(s);
  }
  push_system_line(t, "Status:");
  push_system_line(t, "  workspace  %s", cfg->workspace_root);
  push_system_line(t, "  session    %s  (%d messages) %s", sid, nmsg, t->title);
  push_system_line(t, "  provider   %s  %s", cfg->provider, cfg->api_base);
  push_system_line(t, "  model      %s  context %ld/%ld tokens (%ld%%)",
                   cfg->model, used, win, win ? used * 100 / win : 0);
  {
    cst_model_info_t mi;
    cst_model_info(cfg->provider, cfg->model, &mi);
    char tag[48];
    cst_model_info_label(&mi, tag, sizeof(tag));
    push_system_line(t, "  model info %s · from %s%s%s", tag, mi.source,
                     cst_models_load_error()[0] ? " · " : "",
                     cst_models_load_error());
  }
  push_system_line(t, "  effort     %s%s", cfg->effort,
                   cst_effort_wire(cfg->provider, cfg->model, cfg->effort)
                       ? ""
                       : "  (not used by this model)");
  char key[512];
  const char *from = NULL;
  int have = cst_creds_resolve(cfg->provider, key, sizeof(key), &from) == 0;
  int same = have && strcmp(key, cfg->api_key) == 0;
  memset(key, 0, sizeof(key));
  push_system_line(t, "  api key    %s",
                   !cfg->api_key[0] ? "missing — /key to enter one"
                   : !same          ? "this run only (--api-key / CST_API_KEY)"
                   : strcmp(from, "saved") == 0 ? "saved (/key to replace)"
                                                : from);
  push_system_line(t, "  protocol   %s · tools %s · mode %s · max steps %d",
                   cst_protocol_name(cfg->protocol),
                   cst_tool_profile_name(cfg->tool_profile),
                   cst_mode_name(cfg->mode), cfg->max_steps);
  char appr[64];
  approval_label(t, appr, sizeof(appr));
  push_system_line(t, "  approval   %s — %s", appr,
                   approval_help(approval_mode(t)));
  push_system_line(t, "  plan       %s",
                   cfg->plan_mode ? "Plan (read-only tools)" : "Build");
  const char *notes = cst_agent_notes(t->agent);
  push_system_line(t, "  notes      %s",
                   notes && notes[0] ? "AGENTS.md loaded" : "(no AGENTS.md)");
  push_system_line(t, "  undo       %d turn(s) can be undone",
                   cst_agent_undo_available(t->agent));
  {
    char *pst = cst_parliament_status_text();
    if (pst && pst[0]) {
      push_system_line(t, "Parliament / Realm:");
      char *p = pst;
      while (*p) {
        char *nl = strchr(p, '\n');
        if (nl)
          *nl = 0;
        if (p[0])
          push_system_line(t, "  %s", p);
        if (!nl)
          break;
        p = nl + 1;
      }
    }
    free(pst);
    if (cst_parliament_is_active() && !cst_parliament_session_ok(NULL, 0))
      push_system_line(t, "  tip        hermit --login  (HERMIT_REALM_PASSWORD)");
  }
  cst_usage_t u;
  cst_agent_usage(t->agent, &u, NULL);
  if (u.requests > 0 && u.prompt > 0)
    push_system_line(t, "  cache      %ld%% of %ld prompt tokens hit  (/cost)",
                     u.cached * 100 / u.prompt, u.prompt);
}

static void push_usage(tui_t *t, const char *label, const cst_usage_t *u) {
  if (u->requests == 0) {
    push_system_line(t, "  %-9s no requests yet", label);
    return;
  }
  long hitp = u->prompt > 0 ? u->cached * 100 / u->prompt : 0;
  push_system_line(t,
                   "  %-9s %d request(s) · prompt %ld (hit %ld = %ld%%, miss "
                   "%ld) · output %ld",
                   label, u->requests, u->prompt, u->cached, hitp, u->miss,
                   u->out);
  if (u->write)
    push_system_line(t, "  %-9s cache write %ld tokens", "", u->write);
  if (u->priced)
    push_system_line(t, "  %-9s %s %s%.4f", "", g_ascii ? "~" : "≈",
                     money_sym(u->currency), u->cost);
}

static void cmd_cost(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  cst_usage_t s, last;
  cst_agent_usage(t->agent, &s, &last);
  push_system_line(t, "Token use and cost (%s):", cfg->model);
  push_usage(t, "session", &s);
  push_usage(t, "last turn", &last);
  cst_price_t p;
  if (cst_model_price(cfg->model, &p) != 0) {
    push_system_line(t, "  price     unknown for this model; set "
                        "CST_PRICE=miss,hit,out[,write[,currency]] (per 1M "
                        "tokens)");
    return;
  }
  const char *c = money_sym(p.currency);
  push_system_line(t,
                   "  price     per 1M tokens: miss %s%.2f · hit %s%.2f · "
                   "output %s%.2f",
                   c, p.miss, c, p.hit, c, p.out);
  if (p.offpeak_half)
    push_system_line(t,
                     "  now       %s (off-peak is half price: outside "
                     "Mon–Fri 9–12 / 14–18 Beijing time)",
                     cst_price_is_peak(time(NULL)) ? "peak" : "off-peak");
}

static void cmd_todo(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  tui_lock(t);
  char *td = t->todo ? xstrdup(t->todo) : NULL;
  tui_unlock(t);
  push_system_line(t, "Tasks:");
  push_lines(t, "  ", td && td[0] ? td : "(no tasks yet)");
  free(td);
}

static void cmd_undo(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  char rep[4096];
  int rc = cst_agent_undo(t->agent, rep, sizeof(rep));
  push_system_line(t, rc == 0 ? "Undo:" : "Undo failed:");
  push_lines(t, "  ", rep);
}

static void cmd_retry(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  char *p = cst_agent_rewind_last_turn(t->agent);
  if (!p) {
    push_system_line(t, "Nothing to retry");
    return;
  }
  reload_hist_from_session(t);
  push_system_line(t, "(retrying the last prompt; file changes were kept — "
                      "/undo first to revert them)");
  free(t->pending_prompt);
  t->pending_prompt = p;
}

static void cmd_diff(tui_t *t, char *arg, int *quit) {
  (void)quit;
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  os_run_result_t st = {0}, df = {0};
  if (os_run_shell_c(cfg->workspace_root, "git status --short", 64 * 1024,
                     &st) != 0 ||
      st.exit_code != 0) {
    push_system_line(t, "/diff needs a git repository");
    free(st.out);
    return;
  }
  char cmd[512];
  snprintf(cmd, sizeof(cmd), "git --no-pager diff --no-color %s%s",
           arg && arg[0] ? "-- " : "", arg ? arg : "");
  os_run_shell_c(cfg->workspace_root, cmd, 512 * 1024, &df);
  push_system_line(t, "git status:");
  push_lines(t, "  ", st.out && st.out[0] ? st.out : "(clean)");
  if (df.out && df.out[0]) {
    block_t *b = blocks_push(&t->hist);
    if (b) {
      b->kind = BLK_TOOL;
      snprintf(b->tool_name, sizeof(b->tool_name), "diff");
      block_set_title(b, "git diff");
      block_set_body(b, df.out, df.out_len);
      snprintf(b->meta, sizeof(b->meta), "done");
      b->expanded = 1;
      /* A snapshot of the workspace, not a live call: no event addresses it. */
      b->finished = 1;
    }
  }
  free(st.out);
  free(df.out);
}

static void cmd_export(tui_t *t, char *arg, int *quit) {
  (void)quit;
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  char sid[128], path[OS_PATH_MAX + 256];
  cst_agent_session_id(t->agent, sid, sizeof(sid));
  if (arg && arg[0] == '/')
    snprintf(path, sizeof(path), "%s", arg);
  else if (arg && arg[0])
    snprintf(path, sizeof(path), "%s/%s", cfg->workspace_root, arg);
  else
    snprintf(path, sizeof(path), "%s/.agent/exports/%s.md", cfg->workspace_root,
             sid);
  char dir[sizeof(path)];
  snprintf(dir, sizeof(dir), "%s", path);
  char *sl = strrchr(dir, '/');
  if (sl) {
    *sl = 0;
    os_mkdir_p(dir, 0755);
  }
  char *md = cst_session_export_md(cst_agent_session(t->agent), t->title, sid,
                                   cfg->model);
  FILE *fp = md ? fopen(path, "wb") : NULL;
  if (!fp) {
    free(md);
    push_system_line(t, "Error: cannot write %s", path);
    return;
  }
  fputs(md, fp);
  free(md);
  if (fclose(fp) != 0) {
    push_system_line(t, "Error: cannot write %s", path);
    return;
  }
  push_system_line(t, "(exported to %s)", path);
}

/* The newest `added` picks, and a warning when the model would not see them. */
static void report_attached(tui_t *t, int added) {
  int n = cst_agent_pending_count(t->agent);
  for (int i = n - added; i < n; i++) {
    char line[256];
    if (i >= 0 &&
        cst_agent_pending_describe(t->agent, i, line, sizeof(line)) == 0)
      push_system_line(t, "Attached %s — it goes with your next message.",
                       line);
  }
  if (added > 0 && cst_agent_sees_images(t->agent) == 0)
    push_system_line(t, "Note: %s does not take images; they are sent as a "
                        "text note until you /model to one that does.",
                     cst_agent_config(t->agent)->model);
}

/* /attach paste: the clipboard image if there is one, else its text goes
 * into the composer. Cleaning and INPUT_CAP handling are shared with the
 * TUI's own paste paths; *truncated reports a cut at the composer limit. */
static int paste_text_into_input(tui_t *t, const char *text, size_t n,
                                 int *truncated) {
  if (truncated)
    *truncated = 0;
  size_t avail = t->in_len < INPUT_CAP ? INPUT_CAP - 1 - t->in_len : 0;
  if (avail == 0) {
    if (truncated)
      *truncated = 1;
    return 0;
  }
  size_t out_cap = avail + 1;
  if (n <= ((size_t)-1 - 2) / 4) {
    size_t want = n * 4 + 2;
    if (want < out_cap)
      out_cap = want;
  }
  char *buf = malloc(out_cap);
  if (!buf)
    return 0;
  int tr = 0;
  size_t k = cst_clean_paste_text(text, n, 0, buf, out_cap, &tr);
  if (k)
    input_insert(t, buf, k);
  free(buf);
  if (truncated)
    *truncated = tr;
  return (int)k;
}

/* /attach: stage files for the next user message -- images, PDFs (reduced to
 * their text) and text. A path is only probed now; the copy starts when the
 * message is sent, where the source is re-checked and a progress bar shown. */
static void cmd_attach(tui_t *t, char *arg, int *quit) {
  (void)quit;
  int n = cst_agent_pending_count(t->agent);
  if (!arg || !arg[0] || strcmp(arg, "list") == 0) {
    if (n == 0) {
      push_system_line(t, "Nothing attached yet. Usage: /attach <path>, "
                          "/attach paste, /attach list, /attach clear");
      return;
    }
    push_system_line(t, "%d attachment%s with the next message (sent once):",
                     n, n > 1 ? "s" : "");
    for (int i = 0; i < n; i++) {
      char line[256];
      if (cst_agent_pending_describe(t->agent, i, line, sizeof(line)) == 0)
        push_system_line(t, "  %d. %s", i + 1, line);
    }
    push_system_line(t, "(/attach clear drops them)");
    return;
  }
  if (strcmp(arg, "clear") == 0 || strcmp(arg, "none") == 0) {
    cst_agent_pending_clear(t->agent);
    push_system_line(t, "Dropped the attachments.");
    return;
  }
  char err[256];
  if (strcmp(arg, "paste") == 0) {
    char *img = NULL;
    size_t len = 0;
    char ierr[256] = "";
    if (cst_clipboard_image(&img, &len, ierr, sizeof(ierr)) == 0) {
      char mime[32] = "", sig[32] = "";
      if (len == 0 ||
          cst_attach_sniff(img, len, sig, sizeof(sig)) != 0) {
        free(img);
        push_system_line(t, "Error: clipboard data is not a supported image "
                            "format");
        return;
      }
      snprintf(mime, sizeof(mime), "%s", sig);
      const char *ext = "png";
      if (strcmp(mime, "image/jpeg") == 0)
        ext = "jpg";
      else if (strcmp(mime, "image/webp") == 0)
        ext = "webp";
      else if (strcmp(mime, "image/gif") == 0)
        ext = "gif";
      else if (strcmp(mime, "image/bmp") == 0)
        ext = "bmp";
      char name[32];
      snprintf(name, sizeof(name), "clipboard.%s", ext);
      int rc =
          cst_agent_defer_bytes(t->agent, name, img, len, err, sizeof(err));
      free(img);
      if (rc != 0) {
        push_system_line(t, "Error: %s", err);
        return;
      }
      report_attached(t, 1);
      return;
    }
    /* Only a genuinely image-less clipboard falls back to pasting text;
     * protocol or format errors must surface instead of being swallowed. */
    if (strstr(ierr, "no image on the clipboard") == NULL) {
      push_system_line(t, "Error: %s",
                       ierr[0] ? ierr : "could not read clipboard image");
      return;
    }
    char *text = NULL;
    size_t tn = 0;
    char terr[256] = "";
    if (cst_clipboard_text(&text, &tn, terr, sizeof(terr)) != 0) {
      if (strstr(terr, "no text on the clipboard"))
        push_system_line(t, "Error: no image or text on the clipboard");
      else
        push_system_line(t, "Error: %s",
                         terr[0] ? terr : "could not read clipboard text");
      return;
    }
    int truncated = 0;
    int added = paste_text_into_input(t, text, tn, &truncated);
    free(text);
    if (added <= 0) {
      push_system_line(t, "(no room in the composer for the clipboard "
                          "text)");
      return;
    }
    if (truncated)
      push_system_line(t, "(pasted %d bytes of clipboard text; truncated "
                          "to fit the composer)", added);
    else
      push_system_line(t, "(pasted %d bytes of clipboard text into the "
                          "composer)", added);
    layout_maybe_grow_input(t);
    return;
  }
  if (cst_agent_defer_file(t->agent, arg, err, sizeof(err)) != 0) {
    push_system_line(t, "Error: %s", err);
    return;
  }
  report_attached(t, 1);
}

/* Classify a picked file by its content only (never by its extension):
 * 1 image, 2 PDF, 3 UTF-8 text, 0 unsupported (reason in why). Only probes
 * stat + header so a large file is not read at paste time. */
static int classify_pasted_file(const char *path, char *why, size_t why_sz) {
  cst_attach_source_t src;
  if (cst_attach_probe_source(path, &src, why, why_sz) != 0)
    return 0;
  return src.kind;
}

/* A paste that is nothing but existing local file paths (a file dropped on
 * the terminal, or copied as a path) attaches copies of those files instead
 * of typing the paths. The file content decides the kind: a fake .png text
 * file is still text, a real PNG with a wrong suffix is still an image. */
void paste_file_paths(tui_t *t) {
  size_t from = t->paste_at, to = t->cur;
  if (to <= from || to - from != t->in_len - t->paste_len0 ||
      to - from > CST_PASTE_MAX_PATHS * CST_PASTE_PATH_MAX)
    return;
  const char *text = t->inbuf + from;
  size_t len = to - from;
  static char paths[CST_PASTE_MAX_PATHS][CST_PASTE_PATH_MAX];
  int n = -1;
  /* An unquoted path may contain spaces: try the whole trimmed paste first. */
  size_t a = 0, b = len;
  while (a < b && (text[a] == ' ' || text[a] == '\t' || text[a] == '\r' ||
                   text[a] == '\n'))
    a++;
  while (b > a && (text[b - 1] == ' ' || text[b - 1] == '\t' ||
                   text[b - 1] == '\r' || text[b - 1] == '\n'))
    b--;
  if (a < b && b - a < CST_PASTE_PATH_MAX) {
    const char *s = text + a;
    size_t sl = b - a;
    if (sl >= 2 && (s[0] == '\'' || s[0] == '"') && s[sl - 1] == s[0]) {
      s++;
      sl -= 2;
    }
    if (sl && sl < CST_PASTE_PATH_MAX) {
      char cand[CST_PASTE_PATH_MAX];
      memcpy(cand, s, sl);
      cand[sl] = 0;
      os_stat_t st;
      if (os_stat(cand, &st) == 0 && st.is_reg) {
        snprintf(paths[0], sizeof(paths[0]), "%s", cand);
        n = 1;
      }
    }
  }
  if (n < 0)
    n = cst_paste_paths(text, len, paths, CST_PASTE_MAX_PATHS);
  if (n <= 0)
    return;
  /* Every token must be an existing regular file; otherwise this is prose or
   * mixed text and must stay untouched in the composer. */
  int kinds[CST_PASTE_MAX_PATHS];
  char why[CST_PASTE_MAX_PATHS][160];
  for (int i = 0; i < n; i++) {
    os_stat_t st;
    if (os_stat(paths[i], &st) != 0 || !st.is_reg)
      return;
    kinds[i] = classify_pasted_file(paths[i], why[i], sizeof(why[i]));
  }
  int bad = 0;
  for (int i = 0; i < n; i++)
    if (!kinds[i])
      bad++;
  if (bad) {
    for (int i = 0; i < n; i++)
      if (!kinds[i])
        push_system_line(t, "Not attached %s: %s", paths[i], why[i]);
    return;
  }
  input_erase(t, from, to);
  int added = 0;
  for (int i = 0; i < n; i++) {
    char err[256];
    if (cst_agent_defer_file(t->agent, paths[i], err, sizeof(err)) == 0)
      added++;
    else
      push_system_line(t, "Error attaching %s: %s", paths[i], err);
  }
  report_attached(t, added);
}

/* Puts text on the terminal's clipboard; returns the bytes sent, 0 on
 * failure. */
size_t osc52_copy(const char *text, size_t n) {
#ifdef _WIN32
  if (os_clipboard_set(text, n) == 0)
    return n; /* conhost has no OSC 52 */
#endif
  static const char b64[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  if (n > 75000)
    n = 75000; /* many terminals cap OSC 52 near 100 KB */
  char *enc = malloc((n + 2) / 3 * 4 + 1);
  if (!enc)
    return 0;
  size_t o = 0;
  for (size_t i = 0; i < n; i += 3) {
    unsigned v = (unsigned char)text[i] << 16;
    if (i + 1 < n)
      v |= (unsigned char)text[i + 1] << 8;
    if (i + 2 < n)
      v |= (unsigned char)text[i + 2];
    enc[o++] = b64[(v >> 18) & 63];
    enc[o++] = b64[(v >> 12) & 63];
    enc[o++] = i + 1 < n ? b64[(v >> 6) & 63] : '=';
    enc[o++] = i + 2 < n ? b64[v & 63] : '=';
  }
  enc[o] = 0;
  if (getenv("TMUX"))
    printf("\033Ptmux;\033\033]52;c;%s\a\033\\", enc);
  else
    printf("\033]52;c;%s\a", enc);
  fflush(stdout);
  free(enc);
  return n;
}

static void cmd_copy(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  const char *text = NULL;
  for (int i = t->hist.n - 1; i >= 0 && !text; i--)
    if (t->hist.items[i].kind == BLK_ASSISTANT && t->hist.items[i].body)
      text = t->hist.items[i].body;
  if (!text || !text[0]) {
    push_system_line(t, "Nothing to copy yet");
    return;
  }
  size_t n = osc52_copy(text, strlen(text));
  if (n)
    push_system_line(t, "(copied %zu bytes of the last reply via " COPY_VIA
                        " — the terminal must allow clipboard access)", n);
}

static void cmd_init(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  free(t->pending_prompt);
  t->pending_prompt = xstrdup(cst_init_prompt());
}

static void cmd_compact(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  char err[512] = {0};
  set_status(t, "compacting…");
  redraw_all(t);
  if (cst_agent_compact(t->agent, err, sizeof(err)) != 0) {
    push_system_line(t, "Error: compact failed: %s", err[0] ? err : "?");
    return;
  }
  after_session_change(t, "(session compacted)");
}

static void set_thinking_all(tui_t *t, int on) {
  for (int i = 0; i < t->hist.n; i++)
    if (t->hist.items[i].kind == BLK_THINK)
      t->hist.items[i].expanded = on;
}

static void cmd_thinking(tui_t *t, char *arg, int *quit) {
  (void)quit;
  if (arg && strcmp(arg, "on") == 0)
    t->show_thinking = 1;
  else if (arg && strcmp(arg, "off") == 0)
    t->show_thinking = 0;
  else
    t->show_thinking = !t->show_thinking;
  set_thinking_all(t, t->show_thinking);
  cst_settings_remember_thinking(t->show_thinking);
  push_system_line(t, "(thinking %s by default)",
                   t->show_thinking ? "expanded" : "collapsed");
}


static void cmd_keys(tui_t *t, char *arg, int *quit) {
  (void)arg;
  run_keys_panel(t, t->busy, quit);
}

static void cmd_details(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
  t->details_all = !t->details_all;
  push_system_line(t, "tool details: %s",
                   t->details_all ? "expanded" : "collapsed");
}

static void cmd_skills(tui_t *t, char *arg, int *quit) {
  (void)quit;
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  char sub[32] = "", rest[OS_PATH_MAX] = "";
  if (arg && arg[0])
    sscanf(arg, "%31s %4095s", sub, rest);

  if (sub[0] && (strcmp(sub, "install") == 0 || strcmp(sub, "update") == 0)) {
    char source[OS_PATH_MAX] = "", sha[80] = "";
    if (rest[0])
      sscanf(rest, "%4095s %79s", source, sha);
    if (!source[0]) {
      push_system_line(t,
                       "Usage: /skills %s <url|path> [pack_sha256]", sub);
      return;
    }
    cst_skill_pack_info_t info;
    char err[400];
    int rc = strcmp(sub, "install") == 0
                 ? cst_skills_pack_install(source, sha[0] ? sha : NULL, &info,
                                           err, sizeof(err))
                 : cst_skills_pack_update(source, sha[0] ? sha : NULL, &info,
                                          err, sizeof(err));
    if (rc != 0) {
      push_system_line(t, "skills %s failed: %s", sub, err);
      return;
    }
    if (cst_tool_find("skill") == NULL)
      cst_skills_register_tool();
    push_system_line(t, "skills %s: %s v%s → %s", sub, info.name, info.version,
                     info.dir);
    return;
  }

  if (sub[0] && strcmp(sub, "packs") == 0) {
    cst_skill_pack_info_t packs[CST_SKILLS_MAX];
    int np = cst_skills_pack_list(packs, CST_SKILLS_MAX);
    if (np == 0) {
      push_system_line(t, "No installed skill packs under config/skills/.");
      return;
    }
    push_system_line(t, "Installed packs (%d):", np);
    for (int i = 0; i < np; i++)
      push_system_line(t, "  %-20s v%-8s %.80s", packs[i].name,
                       packs[i].version, packs[i].desc);
    return;
  }

  cst_skill_t *v = calloc(CST_SKILLS_MAX, sizeof(*v));
  if (!v)
    return;
  int n = cst_skills_list(cfg->workspace_root, v, CST_SKILLS_MAX);
  if (strcmp(sub, "reload") == 0) {
    if (n > 0 && cst_tool_find("skill") == NULL)
      cst_skills_register_tool();
    push_system_line(t, "(skills reloaded: %d found)", n);
  }
  if (n == 0) {
    push_system_line(t, "No skills. Add <dir>/SKILL.md under .agent/skills/ "
                        "or /skills install <url|zip|dir>, then /skills "
                        "reload.");
    free(v);
    return;
  }
  if (!sub[0] || strcmp(sub, "list") == 0 || strcmp(sub, "reload") == 0) {
    if (!sub[0]) {
      static char items[CST_SKILLS_MAX][128];
      for (int i = 0; i < n; i++)
        snprintf(items[i], sizeof(items[i]), "%-20.20s %-9.9s %.90s", v[i].name,
                 v[i].source, v[i].desc);
      int pick = picker_run(t, "Skills (Enter: /skill NAME …)", items, n, 0);
      if (pick >= 0) {
        char line[128];
        snprintf(line, sizeof(line), "/skill %s ", v[pick].name);
        input_set(t, line);
      }
      free(v);
      return;
    }
  }
  if (sub[0] && strcmp(sub, "list") != 0 && strcmp(sub, "reload") != 0) {
    push_system_line(t, "Usage: /skills [list|reload|packs|install "
                        "<url|path> [sha256]|update <name|url|path>]");
    free(v);
    return;
  }
  push_system_line(t, "Skills (%d):", n);
  for (int i = 0; i < n; i++)
    push_system_line(t, "  %-20s %-10s %.100s", v[i].name, v[i].source,
                     v[i].desc);
  free(v);
}

static void cmd_skill(tui_t *t, char *arg, int *quit) {
  (void)quit;
  char name[64] = "";
  if (arg)
    sscanf(arg, "%63s", name);
  if (!name[0]) {
    cmd_skills(t, NULL, quit);
    return;
  }
  const char *task = arg + strlen(name);
  while (*task == ' ')
    task++;
  char *p = cst_skill_prompt(cst_agent_config(t->agent)->workspace_root, name,
                             task);
  if (!p) {
    push_system_line(t, "No skill named '%s' (/skills lists them)", name);
    return;
  }
  free(t->pending_prompt);
  t->pending_prompt = p;
}

static const char *mcp_state_name(int st) {
  switch (st) {
  case CST_MCP_STARTING:
    return "starting";
  case CST_MCP_READY:
    return "ready";
  case CST_MCP_FAILED:
    return "failed";
  case CST_MCP_EXITED:
    return "exited";
  default:
    return "off";
  }
}

static void reload_extensions(tui_t *t) {
  cst_extensions_unload();
  char rep[256];
  cst_extensions_load(cst_agent_config(t->agent), rep, sizeof(rep));
  push_system_line(t, "(extensions reloaded%s%s)", rep[0] ? ": " : "", rep);
}

static void cmd_plugins(tui_t *t, char *arg, int *quit) {
  (void)quit;
  const char *ws = cst_agent_config(t->agent)->workspace_root;
  if (arg && (strcmp(arg, "trust") == 0 || strcmp(arg, "untrust") == 0)) {
    int on = arg[0] == 't';
    if (cst_settings_trust(ws, on) != 0) {
      push_system_line(t, "(could not save settings)");
      return;
    }
    push_system_line(t, on ? "Workspace trusted: .agent/plugins and "
                             ".agent/mcp.json will load."
                           : "Workspace no longer trusted.");
    reload_extensions(t);
    return;
  }
  if (arg && strcmp(arg, "reload") == 0) {
    reload_extensions(t);
    return;
  }
  cst_plugin_info_t info[CST_PLUGINS_MAX];
  int n = cst_plugins_info(info, CST_PLUGINS_MAX);
  push_system_line(t, "Workspace %s (/plugins %s)",
                   cst_settings_trusted(ws) ? "trusted" : "not trusted",
                   cst_settings_trusted(ws) ? "untrust" : "trust");
  if (n == 0) {
    push_system_line(t, "No plugins. Add <dir>/plugin.json under "
                        ".agent/plugins/ (trusted workspaces) or plugins/ in "
                        "the config dir, then /plugins reload.");
    return;
  }
  for (int i = 0; i < n; i++) {
    push_system_line(t, "  %-18s %-9s %s%d tool%s%s%s%s", info[i].name,
                     info[i].source, info[i].version[0] ? info[i].version : "",
                     info[i].ntools, info[i].ntools == 1 ? "" : "s",
                     info[i].nhooks ? " · hooks" : "",
                     info[i].nmcp ? " · mcp" : "",
                     info[i].nskills_root ? " · skills" : "");
    if (info[i].desc[0])
      push_system_line(t, "    %.110s", info[i].desc);
    for (int k = 0; k < info[i].nerrors; k++)
      push_system_line(t, "    error: %.150s", info[i].errors[k]);
    if (info[i].hook_error[0])
      push_system_line(t, "    hook: %.150s", info[i].hook_error);
  }
}

static void cmd_mcp(tui_t *t, char *arg, int *quit) {
  (void)quit;
  if (arg && (strcmp(arg, "reload") == 0 || strcmp(arg, "restart") == 0)) {
    reload_extensions(t);
    return;
  }
  cst_mcp_info_t mi[CST_MCP_MAX];
  int n = cst_mcp_info(mi, CST_MCP_MAX);
  if (n == 0) {
    push_system_line(t, "No MCP servers. Add {\"mcpServers\": {\"name\": "
                        "{\"command\": …, \"args\": […]}}} to mcp.json in "
                        "the config dir (or .agent/mcp.json in a trusted "
                        "workspace), then /mcp reload.");
    return;
  }
  push_system_line(t, "MCP servers (%d):", n);
  for (int i = 0; i < n; i++) {
    push_system_line(t, "  %-16s %-9s %-14s %s", mi[i].name,
                     mcp_state_name(mi[i].state), mi[i].source,
                     mi[i].command);
    if (mi[i].state == CST_MCP_READY)
      push_system_line(t, "    %d tool%s as mcp__%s__*", mi[i].ntools,
                       mi[i].ntools == 1 ? "" : "s", mi[i].name);
    else if (mi[i].error[0])
      push_system_line(t, "    %s", mi[i].error);
  }
}

static void show_subagent(tui_t *t, const char *pid,
                          const cst_subagent_rec_t *rec) {
  const char *ws = cst_agent_config(t->agent)->workspace_root;
  char path[OS_PATH_MAX];
  if (cst_subagent_path(ws, pid, rec->file, path, sizeof(path)) != 0)
    return;
  cst_session_t *s = cst_session_open(path);
  if (!s) {
    push_system_line(t, "(cannot open %s)", path);
    return;
  }
  push_system_line(t, "── %s · %s: %s (%s · %d steps · %d tool calls · %.1f s)",
                   rec->file, rec->role, rec->desc, rec->status, rec->steps,
                   rec->tools, rec->ms / 1000.0);
  push_system_line(t, "  model: %s/%s · requests: %d/%d · input/output: %ld/%ld",
                   rec->provider, rec->model, rec->requests, rec->max_steps,
                   rec->prompt_tokens, rec->output_tokens);
  if (rec->cache_known)
    push_system_line(t, "  cache read/write: %ld/%ld", rec->cached_tokens, rec->cache_write_tokens);
  else push_system_line(t, "  cache: unknown (not reported by provider)");
  if (rec->priced) push_system_line(t, "  cost: %s%.6f", rec->currency, rec->cost);
  int n = cst_session_count(s);
  const char *final = NULL;
  for (int i = 0; i < n; i++) {
    const cst_message_t *m = cst_session_get(s, i);
    if (!m->content || cst_message_is_note(m))
      continue;
    if (m->role == CST_ROLE_USER && !m->tool_call_id[0]) {
      push_system_line(t, "  prompt: %.300s", m->content);
    } else if (m->tool_name[0]) {
      int lines = 1;
      for (const char *c = m->content; *c; c++)
        lines += *c == '\n';
      push_system_line(t, "  · %s (%d line%s)", m->tool_name, lines,
                       lines == 1 ? "" : "s");
    } else if (m->role == CST_ROLE_ASSISTANT && m->content[0] &&
               !m->tool_calls_json) {
      final = m->content;
    }
  }
  if (final) {
    push_system_line(t, "  report:");
    int shown = 0;
    for (const char *p = final; *p && shown < 60; shown++) {
      const char *nl = strchr(p, '\n');
      int len = nl ? (int)(nl - p) : (int)strlen(p);
      push_system_line(t, "    %.*s", len > 400 ? 400 : len, p);
      p = nl ? nl + 1 : p + len;
    }
  }
  push_system_line(t, "  transcript: %s", path);
  cst_session_close(s);
}

static const char *job_str(const cJSON *o, const char *key) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
  return cJSON_IsString(v) ? v->valuestring : "";
}
static int job_num(const cJSON *o, const char *key) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
  return cJSON_IsNumber(v) ? v->valueint : 0;
}
/* The raw state blob is unreadable at the height of a stuck job, which is
 * exactly when someone reaches for /task state: show a table instead, with the
 * ids /task cancel takes and the age that says which job is the stuck one. */
static void task_print_state(tui_t *t, cst_runtime_t *rt) {
  char *s = cst_runtime_json(rt);
  cJSON *o = s ? cJSON_Parse(s) : NULL;
  if (!o) { push_system_line(t, "%s", s ? s : "{}"); free(s); return; }
  const cJSON *jobs = cJSON_GetObjectItemCaseSensitive(o, "jobs");
  const cJSON *j;
  int live = 0, done = 0, total = 0;
  cJSON_ArrayForEach(j, jobs) {
    const char *st = job_str(j, "status");
    total++;
    if (!strcmp(st, "queued") || !strncmp(st, "running", 7)) live++; else done++;
  }
  push_system_line(t, "task: %s · revision %d · %d job(s): %d running, %d finished%s%s",
                   job_str(o, "status"), job_num(o, "revision"), total, live, done,
                   job_num(o, "read_only") ? " · read-only" : "",
                   job_num(o, "paused") ? " · paused" : "");
  if (!total) { push_system_line(t, "  no jobs yet"); }
  int shown = 0;
  cJSON_ArrayForEach(j, jobs) {
    const char *st = job_str(j, "status");
    if (++shown > 12) { push_system_line(t, "  … %d more (see /task json)", total - 12); break; }
    char when[64];
    if (!strcmp(st, "queued"))
      snprintf(when, sizeof(when), "waiting");
    else if (!strncmp(st, "running", 7))
      snprintf(when, sizeof(when), "%lds in", (long)(job_num(j, "running_ms") / 1000));
    else
      snprintf(when, sizeof(when), "%lds, exit %d",
               (long)(job_num(j, "duration_ms") / 1000), job_num(j, "exit_code"));
    const char *res = job_str(j, "resource");
    push_system_line(t, "  %-12s %-7s %-16s %-12s%s%s", job_str(j, "job_id"),
                     job_str(j, "kind"), st, when, res[0] ? " · " : "", res);
  }
  if (live)
    push_system_line(t, "  free a stuck job: /task cancel ID (a second cancel "
                        "is accepted once the first one did not stop it)");
  cJSON_Delete(o); free(s);
}
static void cmd_task(tui_t *t, char *arg, int *quit) {
  (void)quit;
  cst_runtime_t *rt = cst_agent_config(t->agent)->runtime;
  if (!arg || !*arg || !strcmp(arg, "state")) { task_print_state(t, rt); return; }
  if (!strcmp(arg, "json")) {
    char *s = cst_runtime_json(rt);
    push_system_line(t, "%s", s ? s : "{}"); free(s); return;
  }
  if (!strncmp(arg, "cancel ", 7) || !strncmp(arg, "force ", 6)) {
    int force = !strncmp(arg, "force ", 6);
    int rc = cst_job_cancel(rt, arg + (force ? 6 : 7), force, "user");
    push_system_line(t, "%s", rc ? "active job not found"
                                : force ? "job cancellation forced"
                                        : "job cancellation requested; cancel "
                                          "again to free a job that ignores it");
    return;
  }
  int ro = !strcmp(arg, "readonly") ? 1 : !strcmp(arg, "write") ? 0 : -1;
  int delegate = !strcmp(arg, "direct") ? 0 : !strcmp(arg, "auto") ? 1 : -1;
  int paused = !strcmp(arg, "pause") ? 1 : !strcmp(arg, "resume") ? 0 : -1;
  if (ro < 0 && delegate < 0 && paused < 0) { push_system_line(t, "Use /task state|json|readonly|write|direct|auto|pause|resume|cancel ID|force ID"); return; }
  cst_agent_control(t->agent, ro, delegate, paused);
  push_system_line(t, "Task controls updated; stale actions will not execute.");
}

static void cmd_agents(tui_t *t, char *arg, int *quit) {
  (void)quit;
  const char *ws = cst_agent_config(t->agent)->workspace_root;
  if (arg && strcmp(arg, "budget") == 0) {
    char *s = cst_workers_budget_json(cst_agent_config(t->agent));
    push_system_line(t, "%s", s ? s : "unavailable"); free(s);
    return;
  }
  if (arg && strncmp(arg, "config ", 7) == 0) {
    char err[256];
    int rc = cst_workers_config_set(ws, arg + 7, err, sizeof(err));
    if (rc == 0) cst_workers_config_apply(cst_agent_config_mut(t->agent));
    push_system_line(t, "%s", rc == 0 ? "Worker configuration saved" : err);
    return;
  }
  if (arg && strcmp(arg, "config") == 0) {
    char *s = cst_workers_config_get(ws);
    push_system_line(t, "%s", s ? s : "cannot read worker config");
    free(s);
    return;
  }
  if (arg && strncmp(arg, "cancel ", 7) == 0) {
    char sid[128]; cst_agent_session_id(t->agent, sid, sizeof(sid));
    push_system_line(t, "%s", cst_worker_cancel(ws, sid, arg + 7) == 0 ?
                     "Worker cancellation requested" : "Running worker not found");
    return;
  }
  cst_agent_role_t *roles = calloc(CST_ROLES_MAX, sizeof(*roles));
  if (!roles)
    return;
  int nr = cst_roles_list(ws, roles, CST_ROLES_MAX);
  char pid[256];
  cst_agent_session_id(t->agent, pid, sizeof(pid));
  static cst_subagent_rec_t recs[64];
  int nrec = cst_subagent_list(ws, pid, recs, 64);
  for (int i = 0; i < nrec; i++)
    if (!recs[i].cache_known)
      recs[i].cached_tokens = -1; /* unknown, not zero cache hits */
  /* one picker: roles insert a prompt prefix, runs open their transcript */
  static char items[CST_ROLES_MAX + 64][128];
  int n = 0;
  for (int i = 0; i < nr; i++)
    snprintf(items[n++], sizeof(items[0]), "role  %-14.14s %-9.9s %.90s",
             roles[i].name, roles[i].profile[0] ? roles[i].profile : "inherit", roles[i].desc);
  for (int i = 0; i < nrec; i++)
    snprintf(items[n++], sizeof(items[0]), "run %.12s %.20s %.12s %d/%d req cache %ld/%ld",
             recs[i].file, recs[i].model, recs[i].status, recs[i].requests,
             recs[i].max_steps, recs[i].cached_tokens, recs[i].prompt_tokens);
  if (cst_tool_find("task") == NULL)
    push_system_line(t, "(the task tool is off: --tools minimal)");
  int pick = picker_run(t, "Agents (Enter: role → ask for it · run → view "
                           "transcript)",
                        items, n, 0);
  if (pick >= 0 && pick < nr) {
    char line[160];
    snprintf(line, sizeof(line), "Use the %s agent (task tool) to ",
             roles[pick].name);
    input_set(t, line);
  } else if (pick >= nr) {
    show_subagent(t, pid, &recs[pick - nr]);
  }
  cst_roles_free(roles, nr);
  free(roles);
}

static void cmd_quit(tui_t *t, char *arg, int *quit) {
  (void)t;
  (void)arg;
  *quit = 1;
}

/* /web: start the HTTP/SSE engine API in the background; designed to
 * run as its own process, so this starts one on the same workspace and leaves
 * the TUI holding the terminal. The child gets a fresh session: two writers on
 * one session file is the one thing that would corrupt it. */
#ifndef _WIN32
#include <fcntl.h>
#include <sys/wait.h> /* waitpid: collect the WebUI started by the last /web */
#endif
#ifndef CST_WEBUI_DEFAULT_PORT
#define CST_WEBUI_DEFAULT_PORT 8787 /* keep in sync with include/cst_webui.h */
#endif
static void cmd_web(tui_t *t, char *arg, int *quit) {
  (void)arg;
  (void)quit;
#ifdef _WIN32
  push_system_line(t, "open another terminal and run: hermit --web");
#else
  static pid_t spawned = 0;
  if (spawned > 0) {          /* collect the one we started last time */
    waitpid(spawned, NULL, WNOHANG);
    spawned = 0;
  }
  char dir[4096], exe[4096 + 16], self[4096 + 16];
  if (os_exe_dir(dir, sizeof(dir)) != 0) {
    push_system_line(t, "cannot locate this binary: run hermit --web yourself");
    return;
  }
  /* Re-exec the image we are actually running, whatever it is called: the
   * installed name is hermit, and a distribution may ship only that. */
  if (os_exe_path(self, sizeof(self)) != 0)
    snprintf(self, sizeof(self), "%s/hermit", dir);
  snprintf(exe, sizeof(exe), "%s", self);
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  const char *ws = (cfg && cfg->workspace_root[0]) ? cfg->workspace_root : ".";
  char logf[4096 + 32];
  snprintf(logf, sizeof(logf), "%s/.agent", ws);
  os_mkdir_p(logf, 0755);
  snprintf(logf, sizeof(logf), "%s/.agent/webui.log", ws);
  /* The WebUI talks to what this session talks to (-b, -m, a /provider
   * switch...). The key goes through the environment, not argv (ps). */
  const char *argv[20];
  int na = 0;
  argv[na++] = HERMIT_BIN;
  argv[na++] = "--web";
  argv[na++] = "--workspace";
  argv[na++] = ws;
  argv[na++] = "--new";
  if (cfg && cfg->provider[0])
    argv[na++] = "--provider", argv[na++] = cfg->provider;
  if (cfg && cfg->model[0])
    argv[na++] = "--model", argv[na++] = cfg->model;
  if (cfg && cfg->api_base[0])
    argv[na++] = "--api-base", argv[na++] = cfg->api_base;
  if (cfg && cfg->effort[0])
    argv[na++] = "--effort", argv[na++] = cfg->effort;
  if (cfg)
    argv[na++] = "--approval", argv[na++] = cst_approval_name(cfg->approval);
  argv[na] = NULL;
  size_t nenv = 0;
  while (environ[nenv])
    nenv++;
  char **envp = calloc(nenv + 2, sizeof(char *));
  char keyvar[600] = "";
  if (!envp) {
    push_system_line(t, "out of memory");
    return;
  }
  size_t ne = 0;
  for (size_t i = 0; i < nenv; i++)
    if (strncmp(environ[i], "CST_API_KEY=", 12) != 0)
      envp[ne++] = environ[i];
  if (cfg && cfg->api_key[0]) {
    snprintf(keyvar, sizeof(keyvar), "CST_API_KEY=%s", cfg->api_key);
    envp[ne++] = keyvar;
  }
  envp[ne] = NULL;
  pid_t pid = fork();
  if (pid < 0) {
    free(envp);
    push_system_line(t, "cannot start a second process");
    return;
  }
  if (pid == 0) {
    setsid();
    /* never inherit the TUI's terminal: its output would land on our screen */
    int in = open("/dev/null", O_RDONLY);
    if (in >= 0 && in != STDIN_FILENO) {
      dup2(in, STDIN_FILENO);
      close(in);
    }
    int fd = open(logf, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
      fd = open("/dev/null", O_WRONLY);
    if (fd >= 0) {
      dup2(fd, STDOUT_FILENO);
      dup2(fd, STDERR_FILENO);
      if (fd > 2)
        close(fd);
    }
    execve(exe, (char *const *)argv, envp);
    _exit(127);
  }
  free(envp);
  spawned = pid;
  /* Wait (2 s at most) for the URL it prints once it listens: the port may
   * come from CST_WEB_PORT, or it may not start at all. */
  char url[512] = "";
  int died = 0;
  for (int i = 0; i < 40 && !url[0] && !died; i++) {
    usleep(50000);
    FILE *fp = fopen(logf, "r");
    char line[512];
    while (fp && fgets(line, sizeof(line), fp)) {
      if (strncmp(line, "webui: http", 11) == 0) {
        line[strcspn(line, "\r\n")] = 0;
        snprintf(url, sizeof(url), "%s", line + 7);
        break;
      }
    }
    if (fp)
      fclose(fp);
    if (!url[0] && waitpid(pid, NULL, WNOHANG) == pid) {
      died = 1;
      spawned = 0;
    }
  }
  /* its --new made the WebUI's session CURRENT; a plain `cst-agent` later
   * should still resume this one */
  char sid[128] = "";
  cst_agent_session_id(t->agent, sid, sizeof(sid));
  if (sid[0])
    cst_agent_store_set_current(ws, sid);
  char msg[4200];
  if (died)
    snprintf(msg, sizeof(msg), "the API server did not start (port busy?): see %s",
             logf);
  else if (url[0])
    snprintf(msg, sizeof(msg), "HTTP/SSE API started: %s (new session)", url);
  else
    snprintf(msg, sizeof(msg), "HTTP/SSE API starting "
                               "(http://127.0.0.1:%d/ unless CST_WEB_PORT says "
                               "otherwise)", CST_WEBUI_DEFAULT_PORT);
  push_system_line(t, msg);
  snprintf(msg, sizeof(msg), "its log: %s", logf);
  push_system_line(t, msg);
#endif
}

/* /forge [list|install <sha>|build <spec.json>]
 *
 * The forge is the on-device half of Hermit: a spec becomes a real APK with
 * its own package name and signature. The command reads the spec from disk
 * (the agent writes it, or /forge writes a starter one) and installs nothing
 * unless asked — a build that lands in the store is the common case. */
static void cmd_forge(tui_t *t, char *arg, int *quit) {
  (void)quit;
  char root[1024];
  if (!cst_forge_default_root(root, sizeof(root))) {
    push_system_line(t, "cannot work out a forge root (set HERMIT_FORGE_ROOT)");
    return;
  }
  char sub[32] = "";
  if (arg)
    sscanf(arg, "%31s", sub);
  if (strcmp(sub, "list") == 0) {
    cst_forge_app_t *apps = calloc(256, sizeof(*apps));
    if (!apps) {
      push_system_line(t, "out of memory");
      return;
    }
    int n = cst_forge_list(root, apps, 256);
    if (n < 0) {
      push_system_line(t, "no forge store at %s yet", root);
      free(apps);
      return;
    }
    if (n == 0)
      push_system_line(t, "no forged apps under %s", root);
    else
      push_system_line(t, "Forged apps (%d) in %s:", n, root);
    for (int i = 0; i < n; i++)
      push_system_line(t, "  %-20.20s v%-4d %8ld  %.8s  %s", apps[i].label,
                       apps[i].version_code, apps[i].bytes, apps[i].out_hex,
                       apps[i].apk_path);
    free(apps);
    return;
  }
  if (strcmp(sub, "install") == 0) {
    char sha[96] = "";
    if (arg)
      sscanf(arg, "%*s %95s", sha);
    cst_forge_app_t *apps = calloc(256, sizeof(*apps));
    if (!apps) {
      push_system_line(t, "out of memory");
      return;
    }
    int n = cst_forge_list(root, apps, 256);
    int hit = -1;
    for (int i = 0; i < n && hit < 0; i++)
      if (sha[0] && strncmp(apps[i].out_hex, sha, strlen(sha)) == 0)
        hit = i;
    if (hit < 0) {
      push_system_line(t, "no such app (try /forge list)");
      free(apps);
      return;
    }
    char path[1300];
    snprintf(path, sizeof(path), "%s", apps[hit].apk_path);
    free(apps);
    push_system_line(t, "installing %s ...", path);
    int rc = cst_forge_cli_install(path, NULL);
    /* A phone cannot install by itself: the file goes to the system
     * installer, which is still waiting for the user. Saying "installed."
     * there would be a lie the user finds out about two seconds later. */
    if (rc != 0)
      push_system_line(t, "install failed.");
    else if (cst_forge_install_is_host())
      push_system_line(t, "handed to the system installer — confirm it there.");
    else
      push_system_line(t, "installed.");
    return;
  }

  /* build: the argument is a spec path, relative to the workspace. */
  char spec[OS_PATH_MAX] = "";
  if (arg && sub[0])
    sscanf(arg, "%*s %4095s", spec);
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  const char *ws = (cfg && cfg->workspace_root[0]) ? cfg->workspace_root : ".";
  char path[OS_PATH_MAX];
  if (!spec[0]) {
    push_system_line(t,
                     "usage: /forge build <spec.json> | /forge list | "
                     "/forge install <sha>");
    push_system_line(t, "store: %s", root);
    return;
  }
  if (spec[0] == '/')
    snprintf(path, sizeof(path), "%s", spec);
  else
    snprintf(path, sizeof(path), "%.2047s/%.2047s", ws, spec);

  char shell[OS_PATH_MAX];
  if (!cst_forge_default_shell(shell, sizeof(shell))) {
    push_system_line(t,
                     "no shell template: run scripts/build_shell.sh (or set "
                     "HERMIT_FORGE_SHELL)");
    return;
  }
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    push_system_line(t, "cannot read %s", path);
    return;
  }
  char *json = NULL;
  size_t jn = 0;
  if (fseek(fp, 0, SEEK_END) == 0) {
    long sz = ftell(fp);
    if (sz >= 0 && fseek(fp, 0, SEEK_SET) == 0) {
      json = malloc((size_t)sz + 1);
      if (json && fread(json, 1, (size_t)sz, fp) == (size_t)sz) {
        json[sz] = 0;
        jn = (size_t)sz;
      } else {
        free(json);
        json = NULL;
      }
    }
  }
  fclose(fp);
  if (!json) {
    push_system_line(t, "cannot read %s", path);
    return;
  }

  push_system_line(t, "forging %s ...", path);
  cst_forge_result_t res;
  char err[512] = "";
  int rc = cst_forge_build_text(shell, json, jn, root, &res, err, sizeof(err));
  free(json);
  if (rc != 0) {
    push_system_line(t, "forge failed: %s", err);
    return;
  }
  push_system_line(t, "%s %s  v%d  %ld bytes", res.cached ? "cached" : "built",
                   res.label, res.version_code, res.apk_bytes);
  push_system_line(t, "  package %s", res.package);
  push_system_line(t, "  apk     %s", res.apk_path);
  push_system_line(t, "  install with: /forge install %.8s", res.out_hex);
}

static void cmd_packages(tui_t *t, char *arg, int *quit) {
  (void)quit;
  char sub[32] = "";
  char rest[1024] = "";
  if (arg && arg[0]) {
    const char *sp = strchr(arg, ' ');
    if (sp) {
      snprintf(sub, sizeof(sub), "%.*s", (int)(sp - arg), arg);
      const char *p = sp + 1;
      while (*p == ' ')
        p++;
      snprintf(rest, sizeof(rest), "%s", p);
    } else {
      snprintf(sub, sizeof(sub), "%s", arg);
    }
  }
  char err[256] = "";
  if (!sub[0] || strcmp(sub, "list") == 0) {
    cst_pkg_info_t v[CST_PKG_MAX];
    int n = cst_pkg_list(v, CST_PKG_MAX);
    if (n <= 0) {
      push_system_line(t, "No packages. /packages install <file.hmpk> or "
                          "hermit package install <file.hmpk>");
      return;
    }
    for (int i = 0; i < n; i++)
      push_system_line(t, "%s %s v%s — %s", v[i].enabled ? "*" : "-", v[i].id,
                       v[i].version, v[i].name);
    return;
  }
  if (strcmp(sub, "reload") == 0) {
    cst_pkg_reload();
    push_system_line(t, "(packages reloaded)");
    return;
  }
  if (strcmp(sub, "enable") == 0 || strcmp(sub, "disable") == 0) {
    if (!rest[0]) {
      push_system_line(t, "Usage: /packages %s ID", sub);
      return;
    }
    if (cst_pkg_enable(rest, strcmp(sub, "enable") == 0, err, sizeof(err)) != 0)
      push_system_line(t, "packages %s failed: %s", sub, err);
    else
      push_system_line(t, "(package %s %sd)", rest, sub);
    return;
  }
  if (strcmp(sub, "remove") == 0) {
    if (!rest[0]) {
      push_system_line(t, "Usage: /packages remove ID");
      return;
    }
    if (cst_pkg_remove(rest, 0, err, sizeof(err)) != 0)
      push_system_line(t, "packages remove failed: %s", err);
    else
      push_system_line(t, "(package %s removed)", rest);
    return;
  }
  if (strcmp(sub, "install") == 0) {
    if (!rest[0]) {
      push_system_line(t, "Usage: /packages install <file.hmpk> [--yes]");
      return;
    }
    char path[1024] = "";
    int yes = 0;
    if (strncmp(rest, "--yes ", 6) == 0) {
      yes = 1;
      snprintf(path, sizeof(path), "%s", rest + 6);
    } else if (strlen(rest) > 6 &&
               strcmp(rest + strlen(rest) - 6, " --yes") == 0) {
      yes = 1;
      snprintf(path, sizeof(path), "%.*s", (int)(strlen(rest) - 6), rest);
    } else {
      snprintf(path, sizeof(path), "%s", rest);
    }
    char *js = cst_pkg_inspect_file_json(path, err, sizeof(err));
    if (!js) {
      push_system_line(t, "packages inspect failed: %s", err);
      return;
    }
    if (!yes) {
      cJSON *o = cJSON_Parse(js);
      const char *id = "", *ver = "", *name = "";
      if (o) {
        const cJSON *a = cJSON_GetObjectItemCaseSensitive(o, "id");
        const cJSON *b = cJSON_GetObjectItemCaseSensitive(o, "version");
        const cJSON *c = cJSON_GetObjectItemCaseSensitive(o, "name");
        if (cJSON_IsString(a)) id = a->valuestring;
        if (cJSON_IsString(b)) ver = b->valuestring;
        if (cJSON_IsString(c)) name = c->valuestring;
      }
      push_system_line(t, "Package preview: %s v%s — %s", id, ver, name);
      const cJSON *perms = o ? cJSON_GetObjectItemCaseSensitive(o, "permissions")
                             : NULL;
      if (cJSON_IsArray(perms) && cJSON_GetArraySize(perms) > 0) {
        char line[512] = "Permissions:";
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, perms) {
          if (!cJSON_IsString(it))
            continue;
          size_t l = strlen(line);
          snprintf(line + l, sizeof(line) - l, " %s", it->valuestring);
        }
        push_system_line(t, "%s", line);
      }
      cJSON_Delete(o);
      free(js);
      push_system_line(t,
                       "Confirm with: /packages install %s --yes", path);
      return;
    }
    free(js);
    if (cst_pkg_install_file(path, NULL, 1, err, sizeof(err)) != 0) {
      push_system_line(t, "packages install failed: %s", err);
      return;
    }
    push_system_line(t, "(package installed: %s)", path);
    return;
  }
  if (strcmp(sub, "inspect") == 0) {
    if (!rest[0]) {
      push_system_line(t, "Usage: /packages inspect <file.hmpk>");
      return;
    }
    char *js = cst_pkg_inspect_file_json(rest, err, sizeof(err));
    if (!js) {
      push_system_line(t, "packages inspect failed: %s", err);
      return;
    }
    cJSON *o = cJSON_Parse(js);
    free(js);
    const char *id = "", *ver = "", *name = "";
    if (o) {
      const cJSON *a = cJSON_GetObjectItemCaseSensitive(o, "id");
      const cJSON *b = cJSON_GetObjectItemCaseSensitive(o, "version");
      const cJSON *c = cJSON_GetObjectItemCaseSensitive(o, "name");
      if (cJSON_IsString(a)) id = a->valuestring;
      if (cJSON_IsString(b)) ver = b->valuestring;
      if (cJSON_IsString(c)) name = c->valuestring;
      cJSON_Delete(o);
    }
    push_system_line(t, "%s v%s — %s", id, ver, name);
    return;
  }
  if (strcmp(sub, "modes") == 0) {
    int n = cst_modes_count();
    for (int i = 0; i < n; i++) {
      const cst_mode_info_t *m = cst_modes_at(i);
      if (!m)
        continue;
      push_system_line(t, "%s %-14s %s", m->builtin ? "builtin" : "package",
                       m->id, m->desc);
    }
    return;
  }
  if (strcmp(sub, "run") == 0) {
    if (!rest[0]) {
      push_system_line(t, "Usage: /packages run [ID] COMMAND [args...]");
      return;
    }
    char *toks[32];
    int nt = 0;
    char *save = NULL;
    for (char *p = strtok_r(rest, " \t", &save); p && nt < 32;
         p = strtok_r(NULL, " \t", &save))
      toks[nt++] = p;
    if (nt == 0) {
      push_system_line(t, "Usage: /packages run [ID] COMMAND [args...]");
      return;
    }
    const char *pkg_id = NULL;
    int ci = 0;
    if (nt >= 2) {
      cst_pkg_info_t v[CST_PKG_MAX];
      int n = cst_pkg_list(v, CST_PKG_MAX);
      for (int i = 0; i < n; i++)
        if (strcmp(v[i].id, toks[0]) == 0) {
          pkg_id = toks[0];
          ci = 1;
          break;
        }
    }
    char *out = NULL;
    if (cst_pkg_run_command(pkg_id, toks[ci], nt - ci - 1, toks + ci + 1, &out,
                            err, sizeof(err)) != 0)
      push_system_line(t, "packages run failed: %s", err);
    else if (out)
      push_system_line(t, "%.*s", (int)strcspn(out, "\n"), out);
    free(out);
    return;
  }
  push_system_line(t, "Usage: /packages [list|reload|modes|enable ID|disable ID|"
                      "remove ID|inspect FILE|install FILE [--yes]|run "
                      "[ID] COMMAND [args...]]");
}

static void refresh_lang_everywhere(tui_t *t) {
  tui_lock(t);
  for (int i = 0; i < t->hist.n; i++)
    t->hist.items[i].rev++;
  t->live.rev++;
  t->paint_force = 1;
  update_completion(t);
  tui_unlock(t);
}

static void cmd_lang_apply(tui_t *t, const char *val) {
  if (cst_i18n_set(val) != 0) {
    push_system_line(t, "%s", cst_tr(CST_STR_USAGE_LANG));
    return;
  }
  cst_lang_t m = cst_i18n_mode();
  const char *save = m == CST_LANG_ZH ? "zh" : m == CST_LANG_EN ? "en" : "auto";
  cst_settings_remember_lang(save);
  refresh_lang_everywhere(t);
  char label[96], msg[192];
  if (m == CST_LANG_AUTO)
    snprintf(label, sizeof(label), "%s (%s)", cst_tr(CST_STR_LANG_ACTIVE_AUTO),
             cst_i18n_lang_code());
  else
    snprintf(label, sizeof(label), "%s", cst_i18n_lang_code());
  cst_trf(CST_STR_LANG_SET_FMT, msg, sizeof(msg), label);
  push_system_line(t, "%s", msg);
  status_idle(t);
}

static void cmd_lang(tui_t *t, char *arg, int *quit) {
  (void)quit;
  if (arg && arg[0]) {
    char val[16];
    size_t n = strlen(arg);
    if (n >= sizeof(val))
      n = sizeof(val) - 1;
    memcpy(val, arg, n);
    val[n] = 0;
    cmd_lang_apply(t, val);
    return;
  }
  char items[3][128];
  snprintf(items[0], 128, "auto  %s (%s)", cst_tr(CST_STR_LANG_ACTIVE_AUTO),
           cst_i18n_lang_code());
  snprintf(items[1], 128, "zh    简体中文");
  snprintf(items[2], 128, "en    English");
  int sel = cst_i18n_mode() == CST_LANG_AUTO ? 0
            : cst_i18n_mode() == CST_LANG_ZH ? 1
                                             : 2;
  int pick = picker_run(t, cst_tr(CST_STR_SETTINGS_LANG), items, 3, sel);
  if (pick < 0)
    return;
  const char *vals[] = {"auto", "zh", "en"};
  cmd_lang_apply(t, vals[pick]);
}

static const slash_cmd_t SLASH[] = {
    {"help", "?", "", "list commands and keys", 1, cmd_help},
    {"new", "clear", "", "start a new session", 0, cmd_new},
    {"session", "sessions resume", "[id]", "pick or switch session", 0,
     cmd_session},
    {"rename", "", "<title>", "name the current session", 1, cmd_rename},
    {"delete", "", "[id]", "delete a session (asks first)", 0, cmd_delete},
    {"model", "", "[name]", "pick or set the model", 0, cmd_model},
    {"provider", "", "[name]", "switch provider (asks for its key)", 0,
     cmd_provider},
    {"key", "apikey", "", "enter or replace the provider's API key", 0,
     cmd_key},
    {"exa", "", "[status|set|test|clear]", "Exa neural search key for web_search",
     1, cmd_exa},
    {"effort", "think", "[none|low|medium|high|xhigh|max]", "reasoning effort",
     0,
     cmd_effort},
    {"protocol", "", "[name]", "pick or set the tool-call protocol", 0,
     cmd_protocol},
    {"tools", "", "[on|off NAME|minimal]", "list or toggle tools", 0,
     cmd_tools},
    {"mode", "", "[name]", "switch working mode (dynamic)", 1, cmd_mode},
    {"permissions", "perms", "[reset]", "show saved always-allow rules", 1,
     cmd_permissions},
    {"sandbox", "", "[reset-labels]", "shell sandbox and labeled folders", 1,
     cmd_sandbox},
    {"approval", "", "[ask|auto|yolo]", "how tools get approved (Shift+Tab)",
     1, cmd_approval},
    {"yolo", "", "", "toggle approving everything", 1, cmd_yolo},
    {"sidebar", "", "", "show or hide the Seat Deck sidebar", 1, cmd_sidebar},
    {"side-ask", "sa 旁问", "[on|off|inject|question]",
     "split-pane read-only 旁问 (same kernel as /api/side_ask)", 1,
     cmd_side_ask},
    {"motion", "", "[on|off]", "Seat Deck ASCII micro-motion", 1, cmd_motion},
    {"mouse", "", "", "toggle mouse support (drag copies)", 1,
     cmd_mouse},
    {"max-steps", "", "[N]", "tool steps allowed per turn", 1, cmd_max_steps},
    {"status", "", "", "session, model, context and settings", 1, cmd_status},
    {"settings", "prefs config", "",
     "unified run settings (model, mode, approval, sandbox…)", 0,
     cmd_settings},
    {"realm", "parliament login", "[status|login|join|stop]",
     "Realm / parliament status, claim chair, join as seat, or stop service", 1,
     cmd_realm},
    {"cost", "usage", "", "tokens, cache hit rate and estimated cost", 1,
     cmd_cost},
    {"todo", "tasks", "", "show the agent's task list", 1, cmd_todo},
    {"undo", "", "", "revert file changes of the last turn", 0, cmd_undo},
    {"retry", "", "", "drop the last reply and ask again", 0, cmd_retry},
    {"diff", "", "[path]", "git status + diff of the workspace", 1, cmd_diff},
    {"compact", "summarize", "", "summarize the context to save tokens", 0,
     cmd_compact},
    {"export", "", "[file]", "write the transcript as Markdown", 1,
     cmd_export},
    {"copy", "", "", "copy the last reply (OSC 52)", 1, cmd_copy},
    {"attach", "image|file", "[path|paste|clear]",
     "send files (image, PDF, text) or clipboard text with the next message",
     1, cmd_attach},
    {"init", "", "", "have the agent write AGENTS.md", 0, cmd_init},
    {"details", "", "", "expand/collapse all tool output", 1, cmd_details},
    {"thinking", "", "[on|off]", "show Thought blocks expanded or collapsed",
     1, cmd_thinking},
    {"keys", "shortcuts", "", "keyboard shortcuts (keybinds.json)", 1,
     cmd_keys},
    {"skills", "", "[list|reload|packs|install|update]",
     "list/install skill packs (SKILL.md)", 0, cmd_skills},
    {"plugins", "", "[trust|untrust|reload]", "plugins and workspace trust", 0,
     cmd_plugins},
    {"packages", "", "[list|reload|enable|disable|remove|inspect|install]",
     "manage .hmpk extension packages", 0, cmd_packages},
    {"mcp", "", "[reload]", "MCP servers and their state", 0, cmd_mcp},
    {"agents", "", "", "sub-agent roles and this session's runs", 0,
     cmd_agents},
    {"task", "jobs", "[state|json|readonly|write|direct|auto|pause|resume]", "task controls and jobs", 1, cmd_task},
    {"skill", "", "<name> [task]", "run a task with a skill loaded", 0,
     cmd_skill},
    {"web", "", "", "start the HTTP/SSE API in the background (127.0.0.1:8787)", 1,
     cmd_web},
    {"forge", "", "[build <spec>|list|install <sha>]",
     "forge an installable APK from a JSON spec", 1, cmd_forge},
    {"lang", "language", "[auto|zh|en]", "interface language: auto / zh / en", 0,
     cmd_lang},
    {"quit", "q exit", "", "quit", 1, cmd_quit},
};

const slash_cmd_t *slash_table(int *n) {
  *n = (int)(sizeof(SLASH) / sizeof(SLASH[0]));
  return SLASH;
}

static int has_alias(const char *list, const char *name) {
  size_t n = strlen(name);
  for (const char *p = list; *p;) {
    size_t w = strcspn(p, " ");
    if (w == n && strncmp(p, name, n) == 0)
      return 1;
    p += w;
    while (*p == ' ')
      p++;
  }
  return 0;
}

/* A token that starts with "/" is a slash command only when it looks like a
 * command name (never a path with another "/" or non-command punctuation) and
 * does not name an existing file on disk. Unknown words like "/foo" still go
 * to the command handler so the "Unknown command" hint keeps working. */
int tui_is_slash_command(const char *line) {
  return cst_line_is_slash_command(line);
}

int tui_slash_prefix_ok(const char *line, size_t cur) {
  return cst_slash_prefix_ok(line, cur);
}

/* Exact name, alias, or unique prefix. */
static const slash_cmd_t *slash_find(const char *name, int *ambiguous) {
  int n;
  const slash_cmd_t *tab = slash_table(&n), *hit = NULL;
  *ambiguous = 0;
  for (int i = 0; i < n; i++)
    if (strcmp(tab[i].name, name) == 0 || has_alias(tab[i].aliases, name))
      return &tab[i];
  size_t len = strlen(name);
  for (int i = 0; len && i < n; i++) {
    if (strncmp(tab[i].name, name, len) == 0) {
      if (hit)
        *ambiguous = 1;
      hit = &tab[i];
    }
  }
  return *ambiguous ? NULL : hit;
}

int handle_slash(tui_t *t, const char *line, int *should_quit) {
  *should_quit = 0;
  if (!line || line[0] != '/')
    return 0;
  char buf[INPUT_CAP];
  snprintf(buf, sizeof(buf), "%s", line + 1);
  char *cmd = buf;
  while (*cmd == ' ')
    cmd++;
  char *arg = cmd + strcspn(cmd, " \n");
  if (*arg) {
    *arg++ = 0;
    while (*arg == ' ')
      arg++;
  }
  size_t al = strlen(arg);
  while (al && (arg[al - 1] == ' ' || arg[al - 1] == '\n'))
    arg[--al] = 0;
  int amb = 0;
  const slash_cmd_t *c = slash_find(cmd, &amb);
  if (!c) {
    push_system_line(t, amb ? "Ambiguous command /%s (try /help)"
                            : "Unknown command /%s (try /help)",
                     cmd);
    return 1;
  }
  if (t->busy && !c->busy_ok) {
    push_system_line(t, "/%s is not available while the agent is working "
                        "(Esc cancels the turn)",
                     c->name);
    return 1;
  }
  char before[sizeof(t->status_msg)];
  memcpy(before, t->status_msg, sizeof(before));
  c->fn(t, arg, should_quit);
  if (strcmp(before, t->status_msg) == 0)
    status_idle(t);
  return 1;
}

/* --- completion ----------------------------------------------------------- */

static void load_files(tui_t *t) {
  if (t->files && since_ms(&t->files_at) < 10000)
    return;
  for (int i = 0; i < t->nfiles; i++)
    free(t->files[i]);
  free(t->files);
  const cst_agent_config_t *cfg = cst_agent_config(t->agent);
  t->nfiles = cst_workspace_files(cfg->workspace_root, &t->files, 20000);
  clock_gettime(CLOCK_MONOTONIC, &t->files_at);
}

void update_completion(tui_t *t) {
  t->comp_n = 0;
  if (t->comp_off || t->in_paste)
    return;
  if (tui_slash_prefix_ok(t->inbuf, t->cur) &&
      memchr(t->inbuf, '\n', t->in_len) == NULL) {
    int n;
    const slash_cmd_t *tab = slash_table(&n);
    size_t len = t->cur - 1;
    for (int i = 0; i < n && t->comp_n < COMP_MAX; i++) {
      if (strncmp(tab[i].name, t->inbuf + 1, len) != 0)
        continue;
      comp_item_t *c = &t->comp[t->comp_n++];
      snprintf(c->text, sizeof(c->text), "/%s %s", tab[i].name, tab[i].args);
      copy_utf8_bytes(c->desc, sizeof(c->desc), slash_desc_i18n(tab[i].name));
    }
    t->comp_kind = 1;
    t->comp_start = 0;
  } else {
    size_t st = t->cur;
    while (st > 0 && t->inbuf[st - 1] != ' ' && t->inbuf[st - 1] != '\n')
      st--;
    if (st >= t->in_len || t->inbuf[st] != '@')
      return;
    char frag[256];
    snprintf(frag, sizeof(frag), "%.*s", (int)(t->cur - st - 1),
             t->inbuf + st + 1);
    load_files(t);
    /* basename prefix matches first, then any substring */
    for (int pass = 0; pass < 2 && t->comp_n < COMP_MAX; pass++) {
      for (int i = 0; i < t->nfiles && t->comp_n < COMP_MAX; i++) {
        const char *f = t->files[i];
        const char *base = strrchr(f, '/');
        base = base ? base + 1 : f;
        int hit = pass == 0 ? strncasecmp(base, frag, strlen(frag)) == 0
                            : (strncasecmp(base, frag, strlen(frag)) != 0 &&
                               strcasestr(f, frag) != NULL);
        if (!hit)
          continue;
        comp_item_t *c = &t->comp[t->comp_n++];
        snprintf(c->text, sizeof(c->text), "@%s", f);
        c->desc[0] = 0;
      }
    }
    t->comp_kind = 2;
    t->comp_start = st;
  }
  if (t->comp_sel >= t->comp_n)
    t->comp_sel = t->comp_n ? t->comp_n - 1 : 0;
}

/* Returns the chosen slash command when the popup was a slash list. */
const slash_cmd_t *accept_completion(tui_t *t) {
  if (t->comp_n <= 0)
    return NULL;
  const comp_item_t *c = &t->comp[t->comp_sel];
  const slash_cmd_t *cmd = NULL;
  char repl[300];
  if (t->comp_kind == 1) {
    char name[64];
    snprintf(name, sizeof(name), "%.*s", (int)strcspn(c->text + 1, " "),
             c->text + 1);
    int amb;
    cmd = slash_find(name, &amb);
    snprintf(repl, sizeof(repl), "/%s ", name);
  } else {
    snprintf(repl, sizeof(repl), "%s ", c->text);
  }
  size_t from = t->comp_start, to = t->cur;
  input_erase(t, from, to);
  t->cur = from;
  input_insert(t, repl, strlen(repl));
  t->comp_n = 0;
  t->comp_off = 1;
  return cmd;
}

void toggle_think(tui_t *t) {
  tui_lock(t);
  int idx = t->focus_think_idx;
  if (idx < 0) {
    for (int i = t->hist.n - 1; i >= 0; i--) {
      if (t->hist.items[i].kind == BLK_THINK) {
        idx = i;
        break;
      }
    }
  }
  if (idx < 0 || idx >= t->hist.n) {
    tui_unlock(t);
    return;
  }
  block_t *b = &t->hist.items[idx];
  if (b->kind != BLK_THINK) {
    tui_unlock(t);
    return;
  }
  b->expanded = !b->expanded;
  /* Keep timed title (Thought · Ns) if already set. */
  if (b->expanded && (!b->title || !b->title[0]))
    block_set_title(b, cst_tr(CST_STR_THOUGHT));
  t->focus_think_idx = idx;
  tui_unlock(t);
  draw_log_f(t);
}

void toggle_last_tool(tui_t *t) {
  tui_lock(t);
  int idx = t->last_tool_idx;
  if (idx < 0 || idx >= t->hist.n ||
      (t->hist.items[idx].kind != BLK_TOOL &&
       t->hist.items[idx].kind != BLK_JOB) ||
      !t->hist.items[idx].finished) {
    idx = -1;
    for (int i = t->hist.n - 1; i >= 0; i--) {
      if ((t->hist.items[i].kind == BLK_TOOL ||
           t->hist.items[i].kind == BLK_JOB) &&
          t->hist.items[i].finished) {
        idx = i;
        break;
      }
    }
  }
  if (idx < 0 || idx >= t->hist.n) {
    tui_unlock(t);
    return;
  }
  block_t *b = &t->hist.items[idx];
  b->expanded = !b->expanded;
  t->last_tool_idx = idx;
  tui_unlock(t);
  draw_log_f(t);
}
