#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include "cst_plugins.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "cst_mcp.h"
#include "cst_sandbox.h"
#include "cst_skills.h"
#include "cst_tools.h"
#include "cst_util.h"

#define PLUGIN_JSON_MAX (256 * 1024)
#define PLUGIN_OUT_MAX (512 * 1024)
#define PLUGIN_TIMEOUT_DEF 60
#define PLUGIN_TIMEOUT_MAX 600
#define PLUGIN_HOOK_TIMEOUT_DEF 30
#define PLUGIN_HOOK_OUT_MAX (256 * 1024)

/* What a registered plugin tool runs. */
typedef struct ptool {
  char tool[CTL_MAX_NAME];
  char plugin[64];
  char dir[OS_PATH_MAX];
  char *shell;           /* complete command line (argv quoted, or raw string) */
  char cwd[OS_PATH_MAX]; /* "" = the workspace root */
  char **env;            /* NULL-terminated "K=V", or NULL */
  char **plats;          /* NULL-terminated platform names, or NULL */
  char *permtag;         /* perm_name, NULL when the class name is fine */
  int parallel;
  int timeout;
  struct ptool *next;
} ptool_t;

/* One lifecycle hook of one plugin. */
typedef struct phook {
  cst_plugin_hook_t kind;
  char plugin[64];
  char dir[OS_PATH_MAX];
  char *shell;
  char cwd[OS_PATH_MAX];
  char **env;
  int timeout;
  struct phook *next;
} phook_t;

static ptool_t *g_tools;
static phook_t *g_hooks; /* load order: user plugins before workspace ones */
static phook_t *g_hook_tail;
static int g_nhooks;
static cst_plugin_info_t g_info[CST_PLUGINS_MAX];
static int g_ninfo;
/* Hooks are subprocesses: they are serialized so two agents cannot interleave
 * a rewrite chain. A run that finds the chain busy (a parallel sub-agent, or
 * a re-entry) skips it: hooks are best effort and never block the agent. */
static pthread_mutex_t g_hook_mu = PTHREAD_MUTEX_INITIALIZER;

static char *slurp(const char *path, size_t max) {
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return NULL;
  cst_buf_t b = {0};
  char tmp[8192];
  size_t n;
  while ((n = fread(tmp, 1, sizeof(tmp), fp)) > 0) {
    if (b.len + n > max) {
      cst_buf_free(&b);
      fclose(fp);
      return NULL;
    }
    cst_buf_append(&b, tmp, n);
  }
  fclose(fp);
  if (!b.buf)
    cst_buf_puts(&b, "");
  cst_strip_bom(b.buf, &b.len);
  return cst_buf_steal(&b);
}

/* POSIX sh single-quoting. */
static void sh_quote(cst_buf_t *b, const char *s) {
  cst_buf_puts(b, "'");
  for (; *s; s++) {
    if (*s == '\'')
      cst_buf_puts(b, "'\\''");
    else
      cst_buf_append(b, s, 1);
  }
  cst_buf_puts(b, "'");
}

static int is_file(const char *p) {
  struct stat st;
  return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static int is_dir(const char *p) {
  struct stat st;
  return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static cst_tool_perm_t parse_perm(const char *s) {
  if (!s)
    return CST_TP_SHELL;
  if (strcmp(s, "read") == 0)
    return CST_TP_READ;
  if (strcmp(s, "write") == 0)
    return CST_TP_WRITE;
  if (strcmp(s, "net") == 0)
    return CST_TP_NET;
  return CST_TP_SHELL;
}

static cst_plugin_info_t *info_of(const char *name) {
  for (int i = 0; i < g_ninfo; i++)
    if (strcmp(g_info[i].name, name) == 0)
      return &g_info[i];
  return NULL;
}

static void add_error(cst_plugin_info_t *info, const char *fmt, ...) {
  if (!info || info->nerrors >= CST_PLUGIN_ERROR_MAX)
    return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(info->errors[info->nerrors], CST_PLUGIN_ERR_LEN, fmt, ap);
  va_end(ap);
  info->nerrors++;
}

/* ${NAME} -> getenv(NAME) (empty when unset), as in the MCP config. */
static char *expand(const char *s) {
  cst_buf_t b = {0};
  while (*s) {
    const char *e;
    if (s[0] == '$' && s[1] == '{' && (e = strchr(s + 2, '}')) != NULL &&
        e - s - 2 < 128) {
      char var[130];
      memcpy(var, s + 2, (size_t)(e - s - 2));
      var[e - s - 2] = 0;
      const char *v = getenv(var);
      if (v)
        cst_buf_puts(&b, v);
      s = e + 1;
    } else {
      cst_buf_append(&b, s, 1);
      s++;
    }
  }
  if (!b.buf)
    cst_buf_puts(&b, "");
  return cst_buf_steal(&b);
}

/* "K=V" is exported to the shell, so the name must be a plain identifier. */
static int env_name_ok(const char *s, size_t n) {
  if (!s || n == 0 || !(isalpha((unsigned char)s[0]) || s[0] == '_'))
    return 0;
  for (size_t i = 1; i < n; i++)
    if (!(isalnum((unsigned char)s[i]) || s[i] == '_'))
      return 0;
  return 1;
}

static void strv_free(char **v) {
  for (int i = 0; v && v[i]; i++)
    free(v[i]);
  free(v);
}

/* "env": {"TOKEN": "${JIRA_TOKEN}"} -> "TOKEN=..." array, or NULL. */
static char **parse_env(const cJSON *env) {
  if (!cJSON_IsObject(env) || cJSON_GetArraySize(env) == 0)
    return NULL;
  int n = cJSON_GetArraySize(env), k = 0;
  char **v = calloc((size_t)n + 1, sizeof(char *));
  if (!v)
    return NULL;
  const cJSON *e = NULL;
  cJSON_ArrayForEach(e, env) {
    if (!cJSON_IsString(e) || !e->string ||
        !env_name_ok(e->string, strlen(e->string)))
      continue;
    char *val = expand(e->valuestring ? e->valuestring : "");
    cst_buf_t kv = {0};
    cst_buf_printf(&kv, "%s=%s", e->string, val ? val : "");
    free(val);
    v[k++] = cst_buf_steal(&kv);
  }
  if (k == 0) {
    free(v);
    return NULL;
  }
  return v;
}

/* "cwd": relative to the plugin directory (its own scripts), or absolute.
 * Silently ignored when it is not an existing directory, so a plugin cannot
 * make every call fail with a typo. */
static int parse_cwd(const cJSON *cwd, const char *dir, char *out,
                     size_t out_sz) {
  out[0] = 0;
  if (!cJSON_IsString(cwd) || !cwd->valuestring[0])
    return 0;
  char full[OS_PATH_MAX * 2];
  const char *p = cwd->valuestring;
  if (os_path_is_abs(p))
    snprintf(full, sizeof(full), "%s", p);
  else if (snprintf(full, sizeof(full), "%s/%s", dir, p) >= (int)sizeof(full))
    return 0;
  char real[OS_PATH_MAX];
  if (os_realpath(full, real, sizeof(real)) != 0 || !is_dir(real))
    return 0;
  snprintf(out, out_sz, "%s", real);
  return 1;
}

/* "platforms": ["desktop"] / ["linux", "win"] ...; NULL when unset. */
static char **parse_plats(const cJSON *pl) {
  if (!cJSON_IsArray(pl) || cJSON_GetArraySize(pl) == 0)
    return NULL;
  int n = cJSON_GetArraySize(pl), k = 0;
  char **v = calloc((size_t)n + 1, sizeof(char *));
  if (!v)
    return NULL;
  const cJSON *it = NULL;
  cJSON_ArrayForEach(it, pl) {
    if (cJSON_IsString(it) && it->valuestring[0])
      v[k++] = strdup(it->valuestring);
  }
  if (k == 0) {
    free(v);
    return NULL;
  }
  return v;
}

/* Is cmd on PATH (or a path to an executable file)? No forks, so it can run
 * at load time. */
static int have_cmd(const char *cmd) {
  if (!cmd || !cmd[0])
    return 0;
  if (strchr(cmd, '/') || strchr(cmd, '\\'))
    return is_file(cmd);
  const char *path = getenv("PATH");
  if (!path)
    return 0;
#ifdef _WIN32
  const char sep = ';';
#else
  const char sep = ':';
#endif
  while (*path) {
    const char *e = strchr(path, sep);
    size_t n = e ? (size_t)(e - path) : strlen(path);
    char full[OS_PATH_MAX * 2];
    struct stat st;
    if (n > 0 &&
        snprintf(full, sizeof(full), "%.*s/%s", (int)n, path, cmd) <
            (int)sizeof(full) &&
        stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
#ifdef _WIN32
      return 1;
#else
      if (st.st_mode & 0111)
        return 1;
#endif
    }
    if (!e)
      break;
    path = e + 1;
  }
  return 0;
}

/* ---------- running a plugin command ---------- */

enum { PRUN_OK = 0, PRUN_TMP, PRUN_WRITE, PRUN_START };

typedef struct {
  const char *shell;
  const char *dir;
  const char *cwd;  /* NULL / "" = the workspace root */
  char *const *env; /* NULL-terminated "K=V", or NULL */
  int timeout;
} prun_t;

/* Run one plugin command in `root` with `stdin_text` on stdin and the
 * plugin environment exported. `tool` is NULL for hooks (no CST_TOOL). */
static int run_cmd(const prun_t *p, const char *root, const char *tool,
                   const char *stdin_text, size_t stdin_len, size_t max_out,
                   int sandbox, os_run_result_t *rr) {
  char tmp[OS_PATH_MAX];
  int fd = os_mkstemp(tmp, sizeof(tmp), "cst-plugin-");
  if (fd < 0)
    return PRUN_TMP;
  if (stdin_len && write(fd, stdin_text, stdin_len) != (ssize_t)stdin_len) {
    close(fd);
    unlink(tmp);
    return PRUN_WRITE;
  }
  close(fd);
  cst_buf_t cmd = {0}, names = {0};
  cst_buf_puts(&cmd, "CST_PLUGIN_DIR=");
  sh_quote(&cmd, p->dir);
  cst_buf_puts(&cmd, " CST_WORKSPACE=");
  sh_quote(&cmd, root);
  cst_buf_puts(&names, "CST_PLUGIN_DIR CST_WORKSPACE");
  if (tool && tool[0]) {
    cst_buf_puts(&cmd, " CST_TOOL=");
    sh_quote(&cmd, tool);
    cst_buf_puts(&names, " CST_TOOL");
  }
  for (int i = 0; p->env && p->env[i]; i++) {
    const char *eq = strchr(p->env[i], '=');
    if (!eq || !env_name_ok(p->env[i], (size_t)(eq - p->env[i])))
      continue;
    /* the name stays bare so the shell reads an assignment; only the value
     * is quoted */
    cst_buf_puts(&cmd, " ");
    cst_buf_append(&cmd, p->env[i], (size_t)(eq - p->env[i]));
    cst_buf_puts(&cmd, "=");
    sh_quote(&cmd, eq + 1);
    cst_buf_append(&names, " ", 1);
    cst_buf_append(&names, p->env[i], (size_t)(eq - p->env[i]));
  }
  cst_buf_puts(&cmd, "; export ");
  cst_buf_puts(&cmd, names.buf ? names.buf : "CST_PLUGIN_DIR");
  cst_buf_puts(&cmd, "; ");
  if (p->cwd && p->cwd[0]) {
    cst_buf_puts(&cmd, "cd ");
    sh_quote(&cmd, p->cwd);
    cst_buf_puts(&cmd,
                 " 2>/dev/null || { echo 'error: plugin working directory is "
                 "not there' >&2; exit 126; }; ");
  }
  cst_buf_puts(&cmd, p->shell);
  cst_buf_puts(&cmd, " < ");
  sh_quote(&cmd, tmp);

  int old = os_get_run_timeout();
  os_set_run_timeout(p->timeout);
  memset(rr, 0, sizeof(*rr));
  int rc = sandbox ? cst_sandbox_run_shell(root, cmd.buf, max_out, rr)
                   : os_run_shell_c(root, cmd.buf, max_out, rr);
  os_set_run_timeout(old);
  cst_buf_free(&cmd);
  cst_buf_free(&names);
  unlink(tmp);
  return rc != 0 ? PRUN_START : PRUN_OK;
}



/* ---------- tools ---------- */

static void set_out(cst_tool_result_t *r, const char *s) {
  free(r->out);
  r->out = strdup(s);
  r->out_len = r->out ? strlen(r->out) : 0;
}

/* Non-READ plugin tools change the world unless the plugin says otherwise. */
static int plugin_parallel(const ctl_tool_call_t *c, void *ud) {
  (void)c;
  const ptool_t *pt = ud;
  return pt && pt->parallel;
}

static int plugin_run(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c,
                      cst_tool_result_t *r, void *ud) {
  const ptool_t *pt = ud;
  r->exit_code = 1;
  const cst_tool_def_t *def = cst_tool_find(pt->tool);
  char *args = cst_tool_args_json(def, c);
  if (!args) {
    set_out(r, "error: cannot create the argument file");
    return 0;
  }
  char root[OS_PATH_MAX];
  if (!ctx->workspace_root ||
      os_realpath(ctx->workspace_root, root, sizeof(root)) != 0)
    snprintf(root, sizeof(root), "%s",
             ctx->workspace_root ? ctx->workspace_root : ".");
  prun_t p;
  memset(&p, 0, sizeof(p));
  p.shell = pt->shell;
  p.dir = pt->dir;
  p.cwd = pt->cwd;
  p.env = pt->env;
  p.timeout = pt->timeout;
  os_run_result_t rr = {0};
  int rc = run_cmd(&p, root, pt->tool, args, strlen(args), PLUGIN_OUT_MAX,
                   ctx->sandbox, &rr);
  free(args);
  if (rc != PRUN_OK) {
    os_run_result_free(&rr);
    set_out(r, rc == PRUN_TMP   ? "error: cannot create the argument file"
                 : rc == PRUN_WRITE
                     ? "error: cannot write the argument file"
                     : "error: could not start the plugin command");
    return 0;
  }
  cst_buf_t out = {0};
  if (rr.out)
    cst_buf_append(&out, rr.out, rr.out_len);
  if (rr.exit_code == 124)
    cst_buf_printf(&out, "\n[plugin %s: timed out after %d s]", pt->plugin,
                   pt->timeout);
  else if (rr.exit_code == 127)
    cst_buf_printf(&out, "\n[plugin %s: command not found — check \"command\" "
                         "in %s/plugin.json]",
                   pt->plugin, pt->dir);
  else if (rr.exit_code == 126 && rr.out && strstr(rr.out, "working directory"))
    cst_buf_printf(&out, "\n[plugin %s: \"cwd\" is not a directory]", pt->plugin);
  if (!out.buf)
    cst_buf_puts(&out, "");
  r->exit_code = rr.exit_code;
  os_run_result_free(&rr);
  r->out_len = out.len;
  r->out = cst_buf_steal(&out);
  return 0;
}

/* argv array -> quoted command line; relative entries found in the plugin
 * directory become absolute. String commands are used as they are. */
static char *build_shell(const cJSON *command, const char *dir) {
  if (cJSON_IsString(command) && command->valuestring[0]) {
    /* a group, so the stdin redirect covers pipelines too */
    cst_buf_t b = {0};
    cst_buf_printf(&b, "{ %s\n}", command->valuestring);
    return cst_buf_steal(&b);
  }
  if (!cJSON_IsArray(command) || cJSON_GetArraySize(command) == 0)
    return NULL;
  cst_buf_t b = {0};
  cst_buf_puts(&b, "exec");
  const cJSON *it = NULL;
  cJSON_ArrayForEach(it, command) {
    if (!cJSON_IsString(it)) {
      cst_buf_free(&b);
      return NULL;
    }
    const char *a = it->valuestring;
    char abs[OS_PATH_MAX * 2];
    if (a[0] && a[0] != '/' && a[0] != '-' &&
        snprintf(abs, sizeof(abs), "%s/%s", dir, a) < (int)sizeof(abs) &&
        is_file(abs))
      a = abs;
    cst_buf_puts(&b, " ");
    sh_quote(&b, a);
  }
  return cst_buf_steal(&b);
}

/* ---------- loading ---------- */

static void load_tools(cst_plugin_info_t *info, const cJSON *root,
                       const char *dir, const char *owner) {
  const cJSON *tools = cJSON_GetObjectItemCaseSensitive(root, "tools");
  const cJSON *t = NULL;
  cJSON_ArrayForEach(t, tools) {
    const cJSON *tn = cJSON_GetObjectItemCaseSensitive(t, "name");
    if (!cJSON_IsString(tn) || !tn->valuestring[0]) {
      add_error(info, "a tool has no name");
      continue;
    }
    char tname[CTL_MAX_NAME];
    cst_tool_sanitize_name(tn->valuestring, tname, sizeof(tname));
    if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(t, "enabled")))
      continue; /* kept in the file, off for now */
    char *shell = build_shell(cJSON_GetObjectItemCaseSensitive(t, "command"),
                              dir);
    if (!shell) {
      add_error(info,
                "tool %s: \"command\" must be a string or an array of strings",
                tname);
      continue;
    }
    /* "requires": programs that must be on PATH. A missing one hides the
     * tool instead of failing the call, so the model never sees a tool that
     * cannot work on this host. */
    const cJSON *req = cJSON_GetObjectItemCaseSensitive(t, "requires");
    const cJSON *rq = NULL;
    int missing = 0;
    cJSON_ArrayForEach(rq, req) {
      if (!cJSON_IsString(rq) || !rq->valuestring[0] || have_cmd(rq->valuestring))
        continue;
      add_error(info, "tool %s: needs %s on PATH", tname, rq->valuestring);
      missing = 1;
    }
    if (missing) {
      free(shell);
      continue;
    }
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(t, "parameters");
    if (!params)
      params = cJSON_GetObjectItemCaseSensitive(t, "inputSchema");
    char *schema = cJSON_IsObject(params)
                       ? cJSON_PrintUnformatted(params)
                       : strdup("{\"type\":\"object\",\"properties\":{}}");
    const cJSON *td = cJSON_GetObjectItemCaseSensitive(t, "description");
    const cJSON *pm = cJSON_GetObjectItemCaseSensitive(t, "perm");
    const cJSON *pn = cJSON_GetObjectItemCaseSensitive(t, "perm_name");
    const cJSON *to = cJSON_GetObjectItemCaseSensitive(t, "timeout");
    ptool_t *pt = calloc(1, sizeof(*pt));
    if (!pt || !schema) {
      free(pt);
      free(schema);
      free(shell);
      continue;
    }
    snprintf(pt->tool, sizeof(pt->tool), "%s", tname);
    snprintf(pt->plugin, sizeof(pt->plugin), "%s", info->name);
    snprintf(pt->dir, sizeof(pt->dir), "%s", dir);
    pt->shell = shell;
    pt->timeout = cJSON_IsNumber(to) && to->valueint > 0
                      ? (to->valueint > PLUGIN_TIMEOUT_MAX ? PLUGIN_TIMEOUT_MAX
                                                           : to->valueint)
                      : PLUGIN_TIMEOUT_DEF;
    pt->env = parse_env(cJSON_GetObjectItemCaseSensitive(t, "env"));
    pt->plats = parse_plats(cJSON_GetObjectItemCaseSensitive(t, "platforms"));
    parse_cwd(cJSON_GetObjectItemCaseSensitive(t, "cwd"), dir, pt->cwd,
              sizeof(pt->cwd));
    if (cJSON_IsString(pn) && pn->valuestring[0])
      pt->permtag = strdup(pn->valuestring);
    pt->parallel =
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(t, "parallel"));
    cst_tool_def_t d;
    memset(&d, 0, sizeof(d));
    d.name = tname;
    d.desc = cJSON_IsString(td) ? td->valuestring : "";
    d.schema_json = schema;
    d.perm = parse_perm(cJSON_IsString(pm) ? pm->valuestring : NULL);
    d.perm_name = pt->permtag;
    d.platforms = (const char *const *)pt->plats;
    d.run_ex = plugin_run;
    d.ud = pt;
    d.owner = owner;
    if (pt->parallel)
      d.parallel = plugin_parallel;
    if (cst_tool_register(&d) != 0) {
      add_error(info, "tool %s: name already taken", tname);
      free(pt->shell);
      strv_free(pt->env);
      strv_free(pt->plats);
      free(pt->permtag);
      free(pt);
    } else {
      pt->next = g_tools;
      g_tools = pt;
      /* A tool for another platform (or one this host cannot run) is
       * registered but never offered, so it does not count as a tool here. */
      if (cst_tool_platform_ok(cst_tool_find(tname)))
        info->ntools++;
      else
        add_error(info, "tool %s: not for this platform (%s)", tname,
                  cst_platform_name());
    }
    free(schema);
  }
}

/* Hook keys in plugin.json, in the order the enum declares them. */
static const struct {
  const char *key;
  cst_plugin_hook_t kind;
} HOOK_KEYS[] = {
    {"before_tool", CST_PLUGIN_HOOK_BEFORE_TOOL},
    {"after_tool", CST_PLUGIN_HOOK_AFTER_TOOL},
    {"turn_begin", CST_PLUGIN_HOOK_TURN_BEGIN},
    {"turn_end", CST_PLUGIN_HOOK_TURN_END},
    {"prompt", CST_PLUGIN_HOOK_PROMPT},
    {"compact", CST_PLUGIN_HOOK_COMPACT},
    {"after_answer", CST_PLUGIN_HOOK_AFTER_ANSWER},
};

#define HOOK_KEY_COUNT (sizeof(HOOK_KEYS) / sizeof(HOOK_KEYS[0]))

static void load_hooks(cst_plugin_info_t *info, const cJSON *root,
                       const char *dir) {
  const cJSON *hooks = cJSON_GetObjectItemCaseSensitive(root, "hooks");
  if (!cJSON_IsObject(hooks))
    return;
  const cJSON *defenv = cJSON_GetObjectItemCaseSensitive(hooks, "env");
  const cJSON *defto = cJSON_GetObjectItemCaseSensitive(hooks, "timeout");
  const cJSON *defcwd = cJSON_GetObjectItemCaseSensitive(hooks, "cwd");
  for (size_t i = 0; i < HOOK_KEY_COUNT; i++) {
    const cJSON *h = cJSON_GetObjectItemCaseSensitive(hooks, HOOK_KEYS[i].key);
    if (!h || cJSON_IsNull(h) || cJSON_IsFalse(h))
      continue;
    /* ["sh", "guard.sh"], a shell string, or {"command": …, "timeout": …} */
    const cJSON *command = h;
    if (cJSON_IsObject(h)) {
      if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(h, "enabled")))
        continue;
      command = cJSON_GetObjectItemCaseSensitive(h, "command");
    }
    char *shell = build_shell(command, dir);
    if (!shell) {
      add_error(info, "hooks.%s: \"command\" must be a string or an array of "
                      "strings",
                HOOK_KEYS[i].key);
      continue;
    }
    phook_t *ph = calloc(1, sizeof(*ph));
    if (!ph) {
      free(shell);
      continue;
    }
    ph->kind = HOOK_KEYS[i].kind;
    ph->shell = shell;
    snprintf(ph->plugin, sizeof(ph->plugin), "%s", info->name);
    snprintf(ph->dir, sizeof(ph->dir), "%s", dir);
    const cJSON *ownenv = cJSON_IsObject(h)
                              ? cJSON_GetObjectItemCaseSensitive(h, "env")
                              : NULL;
    ph->env = parse_env(ownenv ? ownenv : defenv);
    const cJSON *cwd = cJSON_IsObject(h)
                           ? cJSON_GetObjectItemCaseSensitive(h, "cwd")
                           : NULL;
    parse_cwd(cwd ? cwd : defcwd, dir, ph->cwd, sizeof(ph->cwd));
    const cJSON *to = cJSON_IsObject(h)
                          ? cJSON_GetObjectItemCaseSensitive(h, "timeout")
                          : NULL;
    int t = cJSON_IsNumber(to) ? to->valueint : 0;
    if (t <= 0 && cJSON_IsNumber(defto))
      t = defto->valueint;
    ph->timeout = t > 0 ? (t > PLUGIN_TIMEOUT_MAX ? PLUGIN_TIMEOUT_MAX : t)
                        : PLUGIN_HOOK_TIMEOUT_DEF;
    if (g_hook_tail)
      g_hook_tail->next = ph;
    else
      g_hooks = ph;
    g_hook_tail = ph;
    g_nhooks++;
    info->nhooks++;
  }
}

static void load_plugin(const char *dir, const char *dirname,
                        const char *source) {
  if (g_ninfo >= CST_PLUGINS_MAX)
    return;
  cst_plugin_info_t *info = &g_info[g_ninfo];
  memset(info, 0, sizeof(*info));
  snprintf(info->dir, sizeof(info->dir), "%s", dir);
  snprintf(info->source, sizeof(info->source), "%s", source);
  cst_tool_sanitize_name(dirname, info->name, sizeof(info->name));
  char pj[OS_PATH_MAX + 16];
  snprintf(pj, sizeof(pj), "%s/plugin.json", dir);
  char *text = slurp(pj, PLUGIN_JSON_MAX);
  if (!text)
    return; /* not a plugin directory */
  g_ninfo++;
  cJSON *root = cJSON_Parse(text);
  free(text);
  if (!cJSON_IsObject(root)) {
    add_error(info, "plugin.json is not a JSON object");
    cJSON_Delete(root);
    return;
  }
  const cJSON *nm = cJSON_GetObjectItemCaseSensitive(root, "name");
  if (cJSON_IsString(nm) && nm->valuestring[0])
    cst_tool_sanitize_name(nm->valuestring, info->name, sizeof(info->name));
  if (info_of(info->name) != info) {
    /* two directories claim one name: tool ownership would collide, and
     * unloading either would drop the other's tools */
    add_error(info, "name %.40s is already loaded; using the directory name",
              info->name);
    cst_tool_sanitize_name(dirname, info->name, sizeof(info->name));
    for (int i = 0; i < g_ninfo - 1; i++)
      if (strcmp(g_info[i].name, info->name) == 0) {
        char uniq[80];
        snprintf(uniq, sizeof(uniq), "%.50s-%s", info->name, dirname);
        cst_tool_sanitize_name(uniq, info->name, sizeof(info->name));
        break;
      }
  }
  if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "disabled"))) {
    add_error(info, "disabled in plugin.json");
    cJSON_Delete(root);
    return;
  }
  const cJSON *vs = cJSON_GetObjectItemCaseSensitive(root, "version");
  if (cJSON_IsString(vs))
    snprintf(info->version, sizeof(info->version), "%s", vs->valuestring);
  else if (cJSON_IsNumber(vs))
    snprintf(info->version, sizeof(info->version), "%g", vs->valuedouble);
  const cJSON *ds = cJSON_GetObjectItemCaseSensitive(root, "description");
  if (cJSON_IsString(ds))
    snprintf(info->desc, sizeof(info->desc), "%s", ds->valuestring);
  char owner[96];
  snprintf(owner, sizeof(owner), "plugin:%.63s", info->name);

  load_tools(info, root, dir, owner);
  load_hooks(info, root, dir);

  const cJSON *sk = cJSON_GetObjectItemCaseSensitive(root, "skills");
  char sdir[OS_PATH_MAX * 2];
  snprintf(sdir, sizeof(sdir), "%s/%s", dir,
           cJSON_IsString(sk) ? sk->valuestring : "skills");
  if (is_dir(sdir)) {
    cst_skills_add_root(sdir, owner);
    info->nskills_root = 1;
  }

  const cJSON *servers = cJSON_GetObjectItemCaseSensitive(root, "mcpServers");
  if (!servers) {
    const cJSON *mcp = cJSON_GetObjectItemCaseSensitive(root, "mcp");
    servers = cJSON_GetObjectItemCaseSensitive(mcp, "mcpServers");
    if (!servers)
      servers = cJSON_GetObjectItemCaseSensitive(mcp, "servers");
  }
  const cJSON *sv = NULL;
  cJSON_ArrayForEach(sv, servers) {
    char *sj = cJSON_PrintUnformatted(sv);
    if (sj && sv->string &&
        cst_mcp_add_config_json(sv->string, sj, dir, owner) == 0)
      info->nmcp++;
    free(sj);
  }
  cJSON_Delete(root);
}

static int scan(const char *root, const char *source) {
  int n = 0;
  os_dir_t *d = os_dir_open(root);
  if (!d)
    return 0;
  char *names[CST_PLUGINS_MAX * 2];
  int nn = 0;
  const os_dirent_t *de;
  while (nn < CST_PLUGINS_MAX * 2 && (de = os_dir_next(d)) != NULL) {
    if (de->name[0] == '.')
      continue;
    names[nn] = strdup(de->name);
    if (names[nn])
      nn++;
  }
  os_dir_close(d);
  for (int i = 1; i < nn; i++)
    for (int j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) {
      char *t = names[j];
      names[j] = names[j - 1];
      names[j - 1] = t;
    }
  for (int i = 0; i < nn; i++) {
    char dir[OS_PATH_MAX];
    if (snprintf(dir, sizeof(dir), "%s/%s", root, names[i]) <
            (int)sizeof(dir) &&
        is_dir(dir)) {
      int before = g_ninfo;
      load_plugin(dir, names[i], source);
      n += g_ninfo > before;
    }
    free(names[i]);
  }
  return n;
}

static int count_plugin_dirs(const char *root) {
  int n = 0;
  os_dir_t *d = os_dir_open(root);
  if (!d)
    return 0;
  const os_dirent_t *de;
  while ((de = os_dir_next(d)) != NULL) {
    char pj[OS_PATH_MAX];
    if (de->name[0] != '.' &&
        snprintf(pj, sizeof(pj), "%s/%s/plugin.json", root, de->name) <
            (int)sizeof(pj) &&
        is_file(pj))
      n++;
  }
  os_dir_close(d);
  return n;
}

int cst_plugins_load(const char *ws, int ws_trusted, int *untrusted) {
  if (untrusted)
    *untrusted = 0;
  int n = 0;
  char p[OS_PATH_MAX];
  if (ws && ws[0]) {
    snprintf(p, sizeof(p), "%s/.agent/plugins", ws);
    if (ws_trusted)
      n += scan(p, "workspace");
    else if (untrusted)
      *untrusted = count_plugin_dirs(p);
  }
  char cfg[OS_PATH_MAX];
  if (os_config_dir(cfg, sizeof(cfg)) == 0) {
    snprintf(p, sizeof(p), "%.4000s/plugins", cfg);
    n += scan(p, "user");
  }
  return n;
}

void cst_plugins_unload(void) {
  for (int i = 0; i < g_ninfo; i++) {
    char owner[96];
    snprintf(owner, sizeof(owner), "plugin:%.63s", g_info[i].name);
    cst_tool_unregister_owner(owner);
  }
  cst_skills_clear_roots("plugin:");
  while (g_tools) {
    ptool_t *n = g_tools->next;
    free(g_tools->shell);
    strv_free(g_tools->env);
    strv_free(g_tools->plats);
    free(g_tools->permtag);
    free(g_tools);
    g_tools = n;
  }
  while (g_hooks) {
    phook_t *n = g_hooks->next;
    free(g_hooks->shell);
    strv_free(g_hooks->env);
    free(g_hooks);
    g_hooks = n;
  }
  g_hook_tail = NULL;
  g_nhooks = 0;
  g_ninfo = 0;
}

int cst_plugins_info(cst_plugin_info_t *out, int max) {
  int n = g_ninfo < max ? g_ninfo : max;
  for (int i = 0; i < n; i++)
    out[i] = g_info[i];
  return n;
}

/* ---------- lifecycle hooks ---------- */

const char *cst_plugin_hook_name(cst_plugin_hook_t h) {
  for (size_t i = 0; i < HOOK_KEY_COUNT; i++)
    if (HOOK_KEYS[i].kind == h)
      return HOOK_KEYS[i].key;
  return "?";
}

int cst_plugin_hook_armed(cst_plugin_hook_t h) {
  if (g_nhooks == 0)
    return 0;
  for (const phook_t *p = g_hooks; p; p = p->next)
    if (p->kind == h)
      return 1;
  return 0;
}

void cst_plugin_hook_out_free(cst_plugin_hook_out_t *out) {
  if (!out)
    return;
  free(out->args);
  free(out->output);
  free(out->reason);
  free(out->next_cot);
  free(out->retry);
  free(out->effort);
  memset(out, 0, sizeof(*out));
}

/* The hook's stdin envelope. */
static char *hook_payload(const phook_t *ph, const cst_plugin_hook_in_t *in) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  cJSON_AddStringToObject(o, "hook", cst_plugin_hook_name(ph->kind));
  cJSON_AddStringToObject(o, "plugin", ph->plugin);
  cJSON_AddStringToObject(o, "plugin_dir", ph->dir);
  if (in) {
    if (in->tool)
      cJSON_AddStringToObject(o, "tool", in->tool);
    if (in->text)
      cJSON_AddStringToObject(o, "text", in->text);
    if (in->output)
      cJSON_AddStringToObject(o, "output", in->output);
    if (in->args) {
      cJSON *a = cJSON_Parse(in->args);
      if (cJSON_IsObject(a))
        cJSON_AddItemToObject(o, "args", a); /* takes ownership */
      else
        cJSON_Delete(a);
    }
    if (ph->kind == CST_PLUGIN_HOOK_AFTER_TOOL ||
        ph->kind == CST_PLUGIN_HOOK_TURN_END)
      cJSON_AddNumberToObject(o, "exit_code", in->exit_code);
    if (ph->kind == CST_PLUGIN_HOOK_TURN_END)
      cJSON_AddNumberToObject(o, "rc", in->rc);
    if (ph->kind == CST_PLUGIN_HOOK_AFTER_ANSWER) {
      cJSON_AddNumberToObject(o, "turn", in->turn);
      cJSON_AddNumberToObject(o, "step", in->step);
      cJSON_AddNumberToObject(o, "tool_calls", in->tool_calls);
      cJSON_AddBoolToObject(o, "has_tool_history", in->has_tool_history ? 1 : 0);
    }
  }
  char *s = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  return s;
}

/* Fold one hook's answer into `out`. Silence is fine; anything that is not
 * the answer object is a failure (fail-open). */
static int hook_apply(const char *json, size_t len, cst_plugin_hook_out_t *out,
                      const cst_plugin_hook_in_t *in) {
  while (len && (json[0] == ' ' || json[0] == '\n' || json[0] == '\r' ||
                 json[0] == '\t')) {
    json++;
    len--;
  }
  while (len && (json[len - 1] == ' ' || json[len - 1] == '\n' ||
                 json[len - 1] == '\r' || json[len - 1] == '\t'))
    len--;
  if (!len)
    return 0;
  cJSON *root = cJSON_ParseWithLength(json, len);
  if (!cJSON_IsObject(root)) {
    cJSON_Delete(root);
    return -1;
  }
  int bad = 0;
  const cJSON *act = cJSON_GetObjectItemCaseSensitive(root, "action");
  const cJSON *args = cJSON_GetObjectItemCaseSensitive(root, "args");
  const cJSON *output = cJSON_GetObjectItemCaseSensitive(root, "output");
  const cJSON *reason = cJSON_GetObjectItemCaseSensitive(root, "reason");
  const cJSON *next_cot = cJSON_GetObjectItemCaseSensitive(root, "next_cot");
  if (cJSON_IsString(act)) {
    if (strcmp(act->valuestring, "deny") == 0)
      out->deny = 1;
    else if (strcmp(act->valuestring, "allow") != 0 &&
             strcmp(act->valuestring, "rewrite") != 0)
      bad = 1;
  }
  if (cJSON_IsObject(args)) {
    /* a rewritten call still has to be a valid call */
    char *s = cJSON_PrintUnformatted(args);
    ctl_tool_call_t tmp;
    if (!s || cst_tool_call_from_native(&tmp, NULL,
                                        in && in->tool ? in->tool : "hook",
                                        s) != 0) {
      free(s);
      bad = 1;
    } else {
      cst_tool_call_clear(&tmp);
      free(out->args);
      out->args = s;
    }
  }
  if (cJSON_IsString(output)) {
    free(out->output);
    out->output = strdup(output->valuestring);
  }
  if (cJSON_IsString(reason) && reason->valuestring[0]) {
    free(out->reason);
    out->reason = strdup(reason->valuestring);
  }
  /* next_cot: short deferred nudge text. Wrong type is ignored (fail-open);
   * overlong strings are truncated at a UTF-8 boundary. Control chars other
   * than tab/LF are stripped so a plugin cannot smuggle binary into the
   * request. */
  if (cJSON_IsString(next_cot) && next_cot->valuestring &&
      next_cot->valuestring[0]) {
    const char *src = next_cot->valuestring;
    char buf[CST_PLUGIN_NEXT_COT_MAX + 1];
    size_t o = 0;
    for (size_t i = 0; src[i] && o < CST_PLUGIN_NEXT_COT_MAX; i++) {
      unsigned char c = (unsigned char)src[i];
      if (c == '\n' || c == '\t' || c >= 0x20)
        buf[o++] = (char)c;
    }
    o = cst_utf8_floor(buf, o);
    while (o && (buf[o - 1] == ' ' || buf[o - 1] == '\n' ||
                 buf[o - 1] == '\t' || buf[o - 1] == '\r'))
      o--;
    buf[o] = 0;
    if (o) {
      free(out->next_cot);
      out->next_cot = strdup(buf);
    }
  }
  const cJSON *retry = cJSON_GetObjectItemCaseSensitive(root, "retry");
  if (cJSON_IsString(retry) && retry->valuestring && retry->valuestring[0]) {
    char buf[CST_PLUGIN_RETRY_MAX + 1]; size_t o = 0;
    for (size_t i = 0; retry->valuestring[i] && o < CST_PLUGIN_RETRY_MAX; i++) {
      unsigned char c = (unsigned char)retry->valuestring[i];
      if (c == '\n' || c == '\t' || c >= 0x20) buf[o++] = (char)c;
    }
    o = cst_utf8_floor(buf, o);
    while (o && (buf[o-1]==' '||buf[o-1]=='\n'||buf[o-1]=='\t'||buf[o-1]=='\r')) o--;
    buf[o]=0;
    if (o) { free(out->retry); out->retry = strdup(buf); }
  }
  const cJSON *eff = cJSON_GetObjectItemCaseSensitive(root, "effort");
  if (cJSON_IsString(eff) && eff->valuestring && eff->valuestring[0]) {
    free(out->effort); out->effort = strdup(eff->valuestring);
  }
  if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "shadow"))) out->shadow = 1;
  cJSON_Delete(root);
  return bad ? -1 : 0;
}

int cst_plugin_hook_run(cst_plugin_hook_t h, const cst_plugin_hook_in_t *in,
                        cst_plugin_hook_out_t *out) {
  if (out)
    memset(out, 0, sizeof(*out));
  if (!in)
    return 0;
  /* A hook that is still running (a parallel sub-agent holds the chain)
   * means this call goes without: hooks never stall the agent. */
  if (pthread_mutex_trylock(&g_hook_mu) != 0)
    return 0;
  char root[OS_PATH_MAX];
  if (!in->workspace || !in->workspace[0] ||
      os_realpath(in->workspace, root, sizeof(root)) != 0)
    snprintf(root, sizeof(root), "%s", in->workspace ? in->workspace : ".");
  int ran = 0;
  /* Each hook sees the previous rewrite, so a chain behaves like one
   * pipeline; a deny stops it. */
  char *args = in->args ? strdup(in->args) : NULL;
  char *text = NULL;
  if (h == CST_PLUGIN_HOOK_AFTER_TOOL || h == CST_PLUGIN_HOOK_PROMPT ||
      h == CST_PLUGIN_HOOK_COMPACT || h == CST_PLUGIN_HOOK_AFTER_ANSWER)
    text = in->output ? strdup(in->output) : NULL;
  for (phook_t *ph = g_hooks; ph && !(out && out->deny); ph = ph->next) {
    if (ph->kind != h)
      continue;
    cst_plugin_hook_in_t cur = *in;
    cur.args = args;
    if (text)
      cur.output = text;
    char *payload = hook_payload(ph, &cur);
    if (!payload)
      continue;
    prun_t p;
    memset(&p, 0, sizeof(p));
    p.shell = ph->shell;
    p.dir = ph->dir;
    p.cwd = ph->cwd;
    p.env = ph->env;
    p.timeout = ph->timeout;
    os_run_result_t rr = {0};
    int rc = run_cmd(&p, root, NULL, payload, strlen(payload),
                     PLUGIN_HOOK_OUT_MAX, 0, &rr);
    free(payload);
    ran++;
    cst_plugin_info_t *info = info_of(ph->plugin);
    if (rc != PRUN_OK) {
      os_run_result_free(&rr);
      if (info)
        snprintf(info->hook_error, sizeof(info->hook_error),
                 "%s: could not start", cst_plugin_hook_name(h));
      continue;
    }
    if (out && hook_apply(rr.out ? rr.out : "", rr.out_len, out, &cur) != 0) {
      if (info)
        snprintf(info->hook_error, sizeof(info->hook_error), "%s: %.32s",
                 cst_plugin_hook_name(h), ph->plugin);
    } else if (info) {
      info->hook_error[0] = 0; /* the last answer was fine */
    }
    os_run_result_free(&rr);
    if (out && out->args) {
      free(args);
      args = strdup(out->args);
    }
    if (text && out && out->output) {
      free(text);
      text = strdup(out->output);
    }
  }
  free(args);
  free(text);
  pthread_mutex_unlock(&g_hook_mu);
  return ran;
}
