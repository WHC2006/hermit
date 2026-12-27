/* Hermit Package (.hmpk) manager and contribution loader.
 *
 * See docs/hmpk.md for the format. This module owns:
 *   - manifest/archive validation and safe extraction
 *   - registry (<config>/packages/registry.json) lifecycle ops
 *   - loading enabled packages: modes, tools, skills, prompts, hooks, commands
 *   - the host callback table handed to script runtimes (ext_runtime_lua.c)
 * One package directory may hold multiple contributions; script runtimes are
 * selected through the pluggable cst_ext_runtime_t interface.
 */
#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_pkg.h"

#include "cJSON.h"
#include "cst_ext.h"
#include "cst_ext_runtime.h"
#include "cst_forge.h"
#include "cst_modes.h"
#include "cst_plugins.h"
#include "cst_skills.h"
#include "cst_tools.h"
#include "cst_util.h"
#include "os_compat.h"

#include <ctype.h>
#include <curl/curl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#define pkg_rmdir _rmdir
#else
#include <unistd.h>
#define pkg_rmdir rmdir
#endif

#define PKG_MAX_FILES 2048
#define PKG_MAX_FILE_BYTES (16u * 1024u * 1024u)
#define PKG_MAX_TOTAL_BYTES (64u * 1024u * 1024u)
#define PKG_MAX_MANIFEST 262144u
#define PKG_PERM_MAX 32
#define PKG_TOOLS_MAX 32
#define PKG_HOOKS_MAX 32
#define PKG_CMDS_MAX 16
#define PKG_PROMPTS_MAX 256
#define PKG_SETTINGS_FILE_MAX (256u * 1024u)

typedef struct {
  char id[64];
  char name[128];
  char version[32];
  char description[400];
  char author[96];
  char homepage[256];
  char origin[512];
  char sha256[65];
  char installed_at[32];
  int enabled;
} pkg_reg_t;

typedef struct {
  char name[64];
  char handler[256];
} pkg_tool_entry_t;

typedef struct {
  char event[32];
  char handler[256];
  int priority;
} pkg_hook_entry_t;

typedef struct {
  char name[64];
  char desc[200];
  char handler[256];
} pkg_cmd_entry_t;

typedef struct {
  char id[64];
  char mode[32];
  int order;
  int prepend;
  char pkg_id[64];
  char *text;
} pkg_prompt_t;

typedef struct loaded_pkg {
  char id[64];
  char name[128];
  char version[32];
  char dir[OS_PATH_MAX];
  char workspace[OS_PATH_MAX];
  char owner[80];
  cJSON *root;
  cst_ext_pkg_t rt;
  cst_ext_host_t host;
  int rt_ready;
  int needs_runtime;
  char load_error[CST_PKG_ERR_LEN];
  char hook_error[CST_PKG_ERR_LEN];
  char log_buf[1024];
  size_t log_len;
  pkg_tool_entry_t tools[PKG_TOOLS_MAX];
  int ntools;
  pkg_hook_entry_t hooks[PKG_HOOKS_MAX];
  int nhooks;
  pkg_cmd_entry_t cmds[PKG_CMDS_MAX];
  int ncmds;
} loaded_pkg_t;

static loaded_pkg_t g_loaded[CST_PKG_MAX];
static int g_nloaded;
static char g_workspace[OS_PATH_MAX];
static int g_trusted;
static pkg_prompt_t g_prompts[PKG_PROMPTS_MAX];
static int g_nprompts;
static pthread_mutex_t g_hook_mu = PTHREAD_MUTEX_INITIALIZER;

static void perr(char *err, size_t n, const char *fmt, ...) {
  if (!err || !n)
    return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(err, n, fmt, ap);
  va_end(ap);
}

static void copy_jstr(char *dst, size_t n, const cJSON *j) {
  if (dst && n) {
    if (cJSON_IsString(j) && j->valuestring)
      snprintf(dst, n, "%s", j->valuestring);
    else
      dst[0] = 0;
  }
}

static const char *jstr(const cJSON *o, const char *key) {
  const cJSON *j = cJSON_GetObjectItemCaseSensitive(o, key);
  return cJSON_IsString(j) && j->valuestring ? j->valuestring : NULL;
}

static int is_num(const cJSON *o, const char *key, double *out) {
  const cJSON *j = cJSON_GetObjectItemCaseSensitive(o, key);
  if (!cJSON_IsNumber(j))
    return 0;
  if (out)
    *out = j->valuedouble;
  return 1;
}

/* ── small filesystem helpers ───────────────────────────────────────────── */

static int ensure_parent(const char *path) {
  char buf[OS_PATH_MAX];
  snprintf(buf, sizeof(buf), "%s", path);
  char *slash = strrchr(buf, '/');
#ifdef _WIN32
  char *bs = strrchr(buf, '\\');
  if (bs && (!slash || bs > slash))
    slash = bs;
#endif
  if (!slash)
    return 0;
  if (slash == buf)
    return 0;
  *slash = 0;
  return os_mkdir_p(buf, 0700);
}

static int read_file_bytes(const char *path, unsigned char **out, size_t *len,
                           size_t max_len, char *err, size_t err_sz) {
  *out = NULL;
  *len = 0;
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    perr(err, err_sz, "cannot open %.200s", path);
    return -1;
  }
  fseek(fp, 0, SEEK_END);
  long sz = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (sz < 0 || (size_t)sz > max_len) {
    fclose(fp);
    perr(err, err_sz, "%.160s exceeds size limit", path);
    return -1;
  }
  unsigned char *buf = malloc((size_t)sz + 1);
  if (!buf) {
    fclose(fp);
    perr(err, err_sz, "out of memory");
    return -1;
  }
  size_t got = fread(buf, 1, (size_t)sz, fp);
  fclose(fp);
  buf[got] = 0;
  *out = buf;
  *len = got;
  return 0;
}

static int write_file_bytes(const char *path, const void *data, size_t len,
                            char *err, size_t err_sz) {
  if (ensure_parent(path) != 0) {
    perr(err, err_sz, "cannot create parent for %.160s", path);
    return -1;
  }
  FILE *fp = fopen(path, "wb");
  if (!fp) {
    perr(err, err_sz, "cannot write %.200s", path);
    return -1;
  }
  if (len && fwrite(data, 1, len, fp) != len) {
    fclose(fp);
    perr(err, err_sz, "short write %.200s", path);
    return -1;
  }
  if (fclose(fp) != 0) {
    perr(err, err_sz, "write failed %.200s", path);
    return -1;
  }
  return 0;
}

static int write_file_atomic(const char *path, const void *data, size_t len,
                             char *err, size_t err_sz) {
  char tmp[OS_PATH_MAX + 32];
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  if (write_file_bytes(tmp, data, len, err, err_sz) != 0)
    return -1;
  if (os_rename_replace(tmp, path) != 0) {
    remove(tmp);
    perr(err, err_sz, "cannot replace %.160s", path);
    return -1;
  }
  return 0;
}

static int remove_tree(const char *path) {
  os_stat_t st;
  if (os_lstat(path, &st) != 0)
    return 0;
  if (!st.is_dir || st.is_link) {
    return remove(path) == 0 ? 0 : -1;
  }
  os_dir_t *d = os_dir_open(path);
  if (d) {
    const os_dirent_t *e;
    while ((e = os_dir_next(d)) != NULL) {
      char child[OS_PATH_MAX];
      os_path_join(child, sizeof(child), path, e->name);
      remove_tree(child);
    }
    os_dir_close(d);
  }
  return pkg_rmdir(path) == 0 ? 0 : -1;
}

/* ── path / name validation ─────────────────────────────────────────────── */

static int valid_pkg_id(const char *s) {
  if (!s || !s[0] || strlen(s) > 63)
    return 0;
  if (!isalnum((unsigned char)s[0]))
    return 0;
  for (const char *p = s; *p; p++) {
    char c = *p;
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.')
      continue;
    return 0;
  }
  return 1;
}

static int valid_contrib_name(const char *s) {
  if (!s || !s[0] || strlen(s) > 63)
    return 0;
  for (const char *p = s; *p; p++) {
    char c = *p;
    if (isalnum((unsigned char)c) || c == '-' || c == '_')
      continue;
    return 0;
  }
  return 1;
}

static int valid_mode_id(const char *s) {
  if (!s || !s[0] || strlen(s) >= CST_MODE_ID_MAX)
    return 0;
  for (const char *p = s; *p; p++) {
    char c = *p;
    if (isalnum((unsigned char)c) || c == '-' || c == '_')
      continue;
    return 0;
  }
  return 1;
}

/* Safe relative path for package contents: no absolute paths, no "..",
 * no backslash, no drive/ADS colon, no control chars. */
static int safe_rel_path(const char *rel, int allow_empty) {
  if (!rel)
    return 0;
  if (!rel[0])
    return allow_empty;
  if (rel[0] == '/' || rel[0] == '\\' || strlen(rel) > 800)
    return 0;
  for (const char *p = rel; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x20 || c == '\\' || c == ':')
      return 0;
  }
  const char *p = rel;
  while (*p) {
    const char *q = strchr(p, '/');
    size_t n = q ? (size_t)(q - p) : strlen(p);
    if (n == 0)
      return 0;
    if (n == 1 && p[0] == '.')
      return 0;
    if (n == 2 && p[0] == '.' && p[1] == '.')
      return 0;
    if (!q)
      break;
    p = q + 1;
  }
  return 1;
}

static int ci_equal(const char *a, const char *b);

static int safe_entry_name(const char *name, int *is_dir) {
  if (is_dir)
    *is_dir = 0;
  if (!name || !name[0] || strlen(name) > 512)
    return 0;
  size_t n = strlen(name);
  int dir = name[n - 1] == '/';
  if (dir) {
    if (is_dir)
      *is_dir = 1;
    char tmp[600];
    if (n >= sizeof(tmp))
      return 0;
    memcpy(tmp, name, n - 1);
    tmp[n - 1] = 0;
    /* allow a pure directory entry */
    return safe_rel_path(tmp, 0);
  }
  if (!safe_rel_path(name, 0))
    return 0;
  /* native code is not loaded in v1 */
  const char *dot = strrchr(name, '.');
  if (dot) {
    static const char *const BAD[] = {".so", ".dll", ".dylib", ".exe",
                                      ".bin", ".apk"};
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
      if (ci_equal(dot, BAD[i]))
        return 0;
    }
  }
  return 1;
}

static int ci_equal(const char *a, const char *b) {
  while (*a && *b) {
    int ca = tolower((unsigned char)*a++);
    int cb = tolower((unsigned char)*b++);
    if (ca != cb)
      return 0;
  }
  return *a == 0 && *b == 0;
}

static int join_under(const char *root, const char *rel, char *out,
                      size_t out_sz, int allow_empty, char *err,
                      size_t err_sz) {
  if (!safe_rel_path(rel, allow_empty)) {
    perr(err, err_sz, "unsafe path: %.160s", rel ? rel : "");
    return -1;
  }
  if (!root || !root[0]) {
    perr(err, err_sz, "no workspace root");
    return -1;
  }
  if (os_path_join(out, out_sz, root, rel && rel[0] ? rel : ".") != 0) {
    perr(err, err_sz, "path too long");
    return -1;
  }
  /* Reject symlinked components inside the root (lexical traversal guard). */
  if (rel && rel[0]) {
    char probe[OS_PATH_MAX];
    const char *p = rel;
    snprintf(probe, sizeof(probe), "%s", root);
    while (*p) {
      const char *q = strchr(p, '/');
      size_t n = q ? (size_t)(q - p) : strlen(p);
      if (n && strlen(probe) + n + 2 < sizeof(probe)) {
        size_t l = strlen(probe);
        probe[l] = '/';
        memcpy(probe + l + 1, p, n);
        probe[l + 1 + n] = 0;
        os_stat_t st;
        if (os_lstat(probe, &st) == 0) {
          if (st.is_link) {
            perr(err, err_sz, "symlink not allowed: %.160s", rel);
            return -1;
          }
        } else {
          break;
        }
      }
      if (!q)
        break;
      p = q + 1;
    }
  }
  /* If the target exists, make sure its realpath stays under root. */
  char real_root[OS_PATH_MAX], real_out[OS_PATH_MAX];
  if (os_realpath(root, real_root, sizeof(real_root)) == 0 &&
      os_realpath(out, real_out, sizeof(real_out)) == 0 &&
      !os_path_under(real_root, real_out)) {
    perr(err, err_sz, "path escapes root: %.160s", rel);
    return -1;
  }
  return 0;
}

/* ── config paths / registry ────────────────────────────────────────────── */

static int packages_dir(char *out, size_t n, int create) {
  char cfg[OS_PATH_MAX];
  if (os_config_dir(cfg, sizeof(cfg)) != 0)
    return -1;
  if (os_path_join(out, n, cfg, "packages") != 0)
    return -1;
  if (create && os_mkdir_p(out, 0700) != 0)
    return -1;
  return 0;
}

static int registry_path(char *out, size_t n) {
  char dir[OS_PATH_MAX];
  if (packages_dir(dir, sizeof(dir), 0) != 0)
    return -1;
  return os_path_join(out, n, dir, "registry.json");
}

static int settings_path(const char *id, char *out, size_t n) {
  char dir[OS_PATH_MAX];
  if (packages_dir(dir, sizeof(dir), 1) != 0)
    return -1;
  char fname[96];
  snprintf(fname, sizeof(fname), "%s.settings.json", id);
  return os_path_join(out, n, dir, fname);
}

static void iso_now(char *out, size_t n) {
  time_t t = time(NULL);
  struct tm tmv;
#ifdef _WIN32
  gmtime_s(&tmv, &t);
#else
  gmtime_r(&t, &tmv);
#endif
  strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &tmv);
}

static int reg_load(pkg_reg_t *out, int max) {
  char path[OS_PATH_MAX];
  if (registry_path(path, sizeof(path)) != 0)
    return 0;
  unsigned char *buf = NULL;
  size_t len = 0;
  char err[160] = "";
  if (read_file_bytes(path, &buf, &len, 4u * 1024u * 1024u, err,
                      sizeof(err)) != 0)
    return 0;
  cJSON *root = cJSON_Parse((char *)buf);
  free(buf);
  if (!root)
    return 0;
  const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "packages");
  if (!cJSON_IsArray(arr))
    arr = root;
  int n = 0;
  const cJSON *it = NULL;
  cJSON_ArrayForEach(it, arr) {
    if (n >= max || !cJSON_IsObject(it))
      continue;
    pkg_reg_t *r = &out[n];
    memset(r, 0, sizeof(*r));
    copy_jstr(r->id, sizeof(r->id), cJSON_GetObjectItemCaseSensitive(it, "id"));
    if (!valid_pkg_id(r->id))
      continue;
    copy_jstr(r->name, sizeof(r->name),
              cJSON_GetObjectItemCaseSensitive(it, "name"));
    copy_jstr(r->version, sizeof(r->version),
              cJSON_GetObjectItemCaseSensitive(it, "version"));
    copy_jstr(r->description, sizeof(r->description),
              cJSON_GetObjectItemCaseSensitive(it, "description"));
    copy_jstr(r->author, sizeof(r->author),
              cJSON_GetObjectItemCaseSensitive(it, "author"));
    copy_jstr(r->homepage, sizeof(r->homepage),
              cJSON_GetObjectItemCaseSensitive(it, "homepage"));
    copy_jstr(r->origin, sizeof(r->origin),
              cJSON_GetObjectItemCaseSensitive(it, "origin"));
    copy_jstr(r->sha256, sizeof(r->sha256),
              cJSON_GetObjectItemCaseSensitive(it, "sha256"));
    copy_jstr(r->installed_at, sizeof(r->installed_at),
              cJSON_GetObjectItemCaseSensitive(it, "installed_at"));
    r->enabled = cJSON_IsTrue(
        cJSON_GetObjectItemCaseSensitive(it, "enabled"));
    n++;
  }
  cJSON_Delete(root);
  return n;
}

static int reg_save(const pkg_reg_t *arr, int n, char *err, size_t err_sz) {
  char path[OS_PATH_MAX];
  if (registry_path(path, sizeof(path)) != 0) {
    perr(err, err_sz, "config directory unavailable");
    return -1;
  }
  cJSON *root = cJSON_CreateObject();
  cJSON *a = cJSON_AddArrayToObject(root, "packages");
  for (int i = 0; i < n; i++) {
    const pkg_reg_t *r = &arr[i];
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", r->id);
    cJSON_AddStringToObject(o, "name", r->name);
    cJSON_AddStringToObject(o, "version", r->version);
    cJSON_AddStringToObject(o, "description", r->description);
    cJSON_AddStringToObject(o, "author", r->author);
    cJSON_AddStringToObject(o, "homepage", r->homepage);
    cJSON_AddStringToObject(o, "origin", r->origin);
    cJSON_AddStringToObject(o, "sha256", r->sha256);
    cJSON_AddStringToObject(o, "installed_at", r->installed_at);
    cJSON_AddBoolToObject(o, "enabled", r->enabled ? 1 : 0);
    cJSON_AddItemToArray(a, o);
  }
  char *s = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!s) {
    perr(err, err_sz, "out of memory");
    return -1;
  }
  int rc = write_file_atomic(path, s, strlen(s), err, err_sz);
  free(s);
  return rc;
}

static int reg_find(pkg_reg_t *arr, int n, const char *id) {
  for (int i = 0; i < n; i++)
    if (strcmp(arr[i].id, id) == 0)
      return i;
  return -1;
}

/* ── manifest validation ────────────────────────────────────────────────── */

static const char *const HOOK_NAMES[] = {
    "before_tool", "after_tool", "turn_begin", "turn_end", "prompt",
    "compact", "after_answer"};

static int hook_event_valid(const char *s) {
  if (!s)
    return 0;
  for (size_t i = 0; i < sizeof(HOOK_NAMES) / sizeof(HOOK_NAMES[0]); i++)
    if (strcmp(s, HOOK_NAMES[i]) == 0)
      return 1;
  return 0;
}

static int perm_valid(const char *p) {
  if (!p || !p[0] || strlen(p) > 160)
    return 0;
  static const char *const EXACT[] = {
      "proc.exec", "tools.invoke", "prompt.override", "mode.override",
      "tool.override", "settings", "session"};
  for (size_t i = 0; i < sizeof(EXACT) / sizeof(EXACT[0]); i++)
    if (strcmp(p, EXACT[i]) == 0)
      return 1;
  if (strncmp(p, "fs.read:", 8) == 0 && p[8])
    return 1;
  if (strncmp(p, "fs.write:", 9) == 0 && p[9])
    return 1;
  if (strncmp(p, "net:", 4) == 0 && p[4])
    return 1;
  if (strncmp(p, "env.read:", 9) == 0 && p[9])
    return 1;
  return 0;
}

static int manifest_has_perm_exact(const cJSON *root, const char *perm) {
  const cJSON *ps = cJSON_GetObjectItemCaseSensitive(root, "permissions");
  const cJSON *p;
  cJSON_ArrayForEach(p, ps) {
    if (cJSON_IsString(p) && p->valuestring &&
        strcmp(p->valuestring, perm) == 0)
      return 1;
  }
  return 0;
}

static int manifest_has_base(const cJSON *root, const char *base) {
  size_t bl = strlen(base);
  const cJSON *ps = cJSON_GetObjectItemCaseSensitive(root, "permissions");
  const cJSON *p;
  cJSON_ArrayForEach(p, ps) {
    if (!cJSON_IsString(p) || !p->valuestring)
      continue;
    if (strcmp(p->valuestring, base) == 0)
      return 1;
    if (strncmp(p->valuestring, base, bl) == 0 && p->valuestring[bl] == ':')
      return 1;
  }
  return 0;
}

static int manifest_has_override(const cJSON *root, const char *perm) {
  return manifest_has_perm_exact(root, perm);
}

static int validate_manifest(cJSON *root, char *err, size_t err_sz) {
  if (!cJSON_IsObject(root)) {
    perr(err, err_sz, "hmpk.json must be a JSON object");
    return -1;
  }
  const char *format = jstr(root, "format");
  if (!format || strcmp(format, "hermit-package/1") != 0) {
    perr(err, err_sz, "unsupported format (expected hermit-package/1)");
    return -1;
  }
  const char *id = jstr(root, "id");
  if (!valid_pkg_id(id)) {
    perr(err, err_sz, "invalid package id");
    return -1;
  }
  const char *name = jstr(root, "name");
  if (!name || !name[0] || strlen(name) > 128) {
    perr(err, err_sz, "name is required");
    return -1;
  }
  const char *version = jstr(root, "version");
  if (!version || !version[0] || strlen(version) > 32) {
    perr(err, err_sz, "version is required");
    return -1;
  }
  const char *desc = jstr(root, "description");
  const char *author = jstr(root, "author");
  const char *home = jstr(root, "homepage");
  if ((desc && strlen(desc) > 400) || (author && strlen(author) > 96) ||
      (home && strlen(home) > 256)) {
    perr(err, err_sz, "metadata field too long");
    return -1;
  }
  const cJSON *api = cJSON_GetObjectItemCaseSensitive(root, "hermit_api");
  if (api && (!cJSON_IsNumber(api) || (int)api->valuedouble != 1)) {
    perr(err, err_sz, "unsupported hermit_api (expected 1)");
    return -1;
  }
  const cJSON *platforms = cJSON_GetObjectItemCaseSensitive(root, "platforms");
  if (platforms && !cJSON_IsArray(platforms)) {
    perr(err, err_sz, "platforms must be an array");
    return -1;
  }
  const cJSON *runtime = cJSON_GetObjectItemCaseSensitive(root, "runtime");
  if (runtime) {
    if (!cJSON_IsObject(runtime)) {
      perr(err, err_sz, "runtime must be an object");
      return -1;
    }
    /* Unknown engines are accepted at manifest level: inspect reports
     * runtime.available=false and loading records a diagnostic instead of
     * silently falling back to another runtime. */
    double api_v = 1;
    if (is_num(runtime, "api_version", &api_v) && (int)api_v != 1) {
      perr(err, err_sz, "unsupported runtime api_version");
      return -1;
    }
    const char *entry = jstr(runtime, "entry");
    if (entry && entry[0] && !safe_rel_path(entry, 0)) {
      perr(err, err_sz, "unsafe runtime.entry");
      return -1;
    }
    double d = 0;
    if (is_num(runtime, "timeout_ms", &d) && (d < 100 || d > 600000)) {
      perr(err, err_sz, "runtime.timeout_ms out of range");
      return -1;
    }
    if (is_num(runtime, "memory_mb", &d) && (d < 1 || d > 512)) {
      perr(err, err_sz, "runtime.memory_mb out of range");
      return -1;
    }
    if (is_num(runtime, "instruction_budget", &d) && d < 1000) {
      perr(err, err_sz, "runtime.instruction_budget too small");
      return -1;
    }
  }
  const cJSON *perms = cJSON_GetObjectItemCaseSensitive(root, "permissions");
  int np = 0;
  if (perms) {
    if (!cJSON_IsArray(perms)) {
      perr(err, err_sz, "permissions must be an array");
      return -1;
    }
    const cJSON *p;
    cJSON_ArrayForEach(p, perms) {
      if (!cJSON_IsString(p) || !perm_valid(p->valuestring)) {
        perr(err, err_sz, "invalid permission");
        return -1;
      }
      if (++np > PKG_PERM_MAX) {
        perr(err, err_sz, "too many permissions");
        return -1;
      }
    }
  }
  const cJSON *contrib = cJSON_GetObjectItemCaseSensitive(root, "contributes");
  if (!contrib)
    return 0;
  if (!cJSON_IsObject(contrib)) {
    perr(err, err_sz, "contributes must be an object");
    return -1;
  }
  static const char *const ARRAYS[] = {"tools", "hooks", "prompts", "modes",
                                       "commands", "skills", "settings"};
  for (size_t i = 0; i < sizeof(ARRAYS) / sizeof(ARRAYS[0]); i++) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(contrib, ARRAYS[i]);
    if (v && !cJSON_IsArray(v)) {
      perr(err, err_sz, "contributes.%s must be an array", ARRAYS[i]);
      return -1;
    }
  }
  const cJSON *it = NULL;
  const cJSON *tools = cJSON_GetObjectItemCaseSensitive(contrib, "tools");
  cJSON_ArrayForEach(it, tools) {
    if (!cJSON_IsObject(it) || !valid_contrib_name(jstr(it, "name"))) {
      perr(err, err_sz, "tool needs a valid name");
      return -1;
    }
    const char *handler = jstr(it, "handler");
    if (!handler || !handler[0]) {
      perr(err, err_sz, "tool %s needs a handler", jstr(it, "name"));
      return -1;
    }
    const char *perm = jstr(it, "perm");
    if (perm && strcmp(perm, "read") != 0 && strcmp(perm, "write") != 0 &&
        strcmp(perm, "shell") != 0 && strcmp(perm, "net") != 0) {
      perr(err, err_sz, "tool %s has invalid perm", jstr(it, "name"));
      return -1;
    }
    const cJSON *schema =
        cJSON_GetObjectItemCaseSensitive(it, "parameters");
    if (!schema)
      schema = cJSON_GetObjectItemCaseSensitive(it, "schema");
    if (schema && !cJSON_IsObject(schema)) {
      perr(err, err_sz, "tool %s schema must be an object",
           jstr(it, "name"));
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "hooks")) {
    if (!cJSON_IsObject(it) || !hook_event_valid(jstr(it, "event"))) {
      perr(err, err_sz, "hook needs a valid event");
      return -1;
    }
    const char *handler = jstr(it, "handler");
    if (!handler || !handler[0]) {
      perr(err, err_sz, "hook needs a handler");
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "prompts")) {
    if (!cJSON_IsObject(it)) {
      perr(err, err_sz, "prompt entry must be an object");
      return -1;
    }
    const char *text = jstr(it, "text");
    const char *file = jstr(it, "file");
    if ((!text || !text[0]) && (!file || !file[0])) {
      perr(err, err_sz, "prompt needs text or file");
      return -1;
    }
    if (file && file[0] && !safe_rel_path(file, 0)) {
      perr(err, err_sz, "unsafe prompt file path");
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "modes")) {
    if (!cJSON_IsObject(it) || !valid_mode_id(jstr(it, "id"))) {
      perr(err, err_sz, "mode needs a valid id");
      return -1;
    }
    const char *pf = jstr(it, "prompt_file");
    if (pf && pf[0] && !safe_rel_path(pf, 0)) {
      perr(err, err_sz, "unsafe mode prompt_file");
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "commands")) {
    if (!cJSON_IsObject(it) || !valid_contrib_name(jstr(it, "name"))) {
      perr(err, err_sz, "command needs a valid name");
      return -1;
    }
    const char *handler = jstr(it, "handler");
    if (!handler || !handler[0]) {
      perr(err, err_sz, "command %s needs a handler", jstr(it, "name"));
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "skills")) {
    if (!cJSON_IsString(it) || !safe_rel_path(it->valuestring, 0)) {
      perr(err, err_sz, "skills entries must be safe relative paths");
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "settings")) {
    const char *key = cJSON_IsObject(it) ? jstr(it, "key") : NULL;
    if (!key || !key[0] || strlen(key) > 64) {
      perr(err, err_sz, "setting needs a key");
      return -1;
    }
  }
  return 0;
}

static void handler_file(const char *handler, const cJSON *root, char *file,
                         size_t file_sz, int *has_colon) {
  file[0] = 0;
  if (has_colon)
    *has_colon = 0;
  if (!handler)
    return;
  const char *colon = strchr(handler, ':');
  if (colon) {
    size_t n = (size_t)(colon - handler);
    if (n < file_sz) {
      memcpy(file, handler, n);
      file[n] = 0;
    }
    if (has_colon)
      *has_colon = 1;
    return;
  }
  const cJSON *rt = cJSON_GetObjectItemCaseSensitive(root, "runtime");
  const char *entry = rt ? jstr(rt, "entry") : NULL;
  if (entry)
    snprintf(file, file_sz, "%s", entry);
}

static int archive_has_entry(const cst_zip_t *z, const char *name) {
  return cst_forge_zip_find(z, name) != NULL;
}

static int zip_read_text(const cst_zip_t *z, const char *name, char **out,
                         size_t *len, size_t max_len, char *err,
                         size_t err_sz) {
  *out = NULL;
  *len = 0;
  const cst_zip_ent_t *e = cst_forge_zip_find(z, name);
  if (!e) {
    perr(err, err_sz, "missing file in archive: %.160s", name);
    return -1;
  }
  if (e->size > max_len) {
    perr(err, err_sz, "file too large: %.160s", name);
    return -1;
  }
  cst_fbuf_t fb;
  cst_fbuf_init(&fb);
  char ferr[160] = "";
  if (cst_forge_zip_read(z, e, &fb, ferr, sizeof(ferr)) != 0) {
    cst_fbuf_free(&fb);
    perr(err, err_sz, "cannot read %.160s: %s", name,
         ferr[0] ? ferr : "bad zip entry");
    return -1;
  }
  char *buf = malloc(fb.len + 1);
  if (!buf) {
    cst_fbuf_free(&fb);
    perr(err, err_sz, "out of memory");
    return -1;
  }
  if (fb.len)
    memcpy(buf, fb.p, fb.len);
  buf[fb.len] = 0;
  *out = buf;
  *len = fb.len;
  cst_fbuf_free(&fb);
  return 0;
}

static int validate_refs(cJSON *root, const cst_zip_t *z, char *err,
                         size_t err_sz) {
  const cJSON *rt = cJSON_GetObjectItemCaseSensitive(root, "runtime");
  const char *entry = rt ? jstr(rt, "entry") : NULL;
  if (entry && entry[0] && !archive_has_entry(z, entry)) {
    perr(err, err_sz, "runtime.entry not found in archive: %.160s", entry);
    return -1;
  }
  const cJSON *contrib = cJSON_GetObjectItemCaseSensitive(root, "contributes");
  if (!contrib)
    return 0;
  int needs_runtime = rt != NULL;
  const cJSON *it = NULL;
  const cJSON *tools = cJSON_GetObjectItemCaseSensitive(contrib, "tools");
  cJSON_ArrayForEach(it, tools) {
    needs_runtime = 1;
    char f[300];
    int colon = 0;
    handler_file(jstr(it, "handler"), root, f, sizeof(f), &colon);
    if (!colon && (!f[0] || !entry)) {
      perr(err, err_sz, "tool handler must name a file or set runtime.entry");
      return -1;
    }
    if (f[0] && !archive_has_entry(z, f)) {
      perr(err, err_sz, "tool handler file not found: %.160s", f);
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "hooks")) {
    needs_runtime = 1;
    char f[300];
    int colon = 0;
    handler_file(jstr(it, "handler"), root, f, sizeof(f), &colon);
    if (!colon && (!f[0] || !entry)) {
      perr(err, err_sz, "hook handler must name a file or set runtime.entry");
      return -1;
    }
    if (f[0] && !archive_has_entry(z, f)) {
      perr(err, err_sz, "hook handler file not found: %.160s", f);
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "commands")) {
    needs_runtime = 1;
    char f[300];
    int colon = 0;
    handler_file(jstr(it, "handler"), root, f, sizeof(f), &colon);
    if (!colon && (!f[0] || !entry)) {
      perr(err, err_sz,
           "command handler must name a file or set runtime.entry");
      return -1;
    }
    if (f[0] && !archive_has_entry(z, f)) {
      perr(err, err_sz, "command handler file not found: %.160s", f);
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "prompts")) {
    const char *file = jstr(it, "file");
    if (file && file[0] && !archive_has_entry(z, file)) {
      perr(err, err_sz, "prompt file not found: %.160s", file);
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "modes")) {
    const char *file = jstr(it, "prompt_file");
    if (file && file[0] && !archive_has_entry(z, file)) {
      perr(err, err_sz, "mode prompt_file not found: %.160s", file);
      return -1;
    }
  }
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "skills")) {
    if (!cJSON_IsString(it))
      continue;
    char prefix[400];
    snprintf(prefix, sizeof(prefix), "%s/", it->valuestring);
    int found = archive_has_entry(z, prefix);
    for (int i = 0; !found && i < z->n; i++)
      if (strncmp(z->ent[i].name, prefix, strlen(prefix)) == 0)
        found = 1;
    if (!found) {
      perr(err, err_sz, "skill path not found: %.160s", it->valuestring);
      return -1;
    }
  }
  (void)needs_runtime;
  return 0;
}

/* ── archive open/validate ──────────────────────────────────────────────── */

static int open_archive(const unsigned char *data, size_t len, cJSON **root_out,
                        cst_zip_t *z, char *sha_out, char *err,
                        size_t err_sz) {
  *root_out = NULL;
  memset(z, 0, sizeof(*z));
  if (!data || !len) {
    perr(err, err_sz, "empty archive");
    return -1;
  }
  if (len > CST_PKG_MAX_BYTES) {
    perr(err, err_sz, "archive too large (%zu bytes, max %u)", len,
         CST_PKG_MAX_BYTES);
    return -1;
  }
  char sha[65];
  cst_forge_sha256_hex(data, len, sha);
  if (sha_out)
    memcpy(sha_out, sha, 65);
  if (cst_forge_zip_open(z, data, len) != 0) {
    perr(err, err_sz, "not a valid ZIP archive");
    return -1;
  }
  if (z->n <= 0 || z->n > PKG_MAX_FILES) {
    perr(err, err_sz, "archive has invalid number of entries (%d)", z->n);
    cst_forge_zip_close(z);
    memset(z, 0, sizeof(*z));
    return -1;
  }
  uint64_t total = 0;
  for (int i = 0; i < z->n; i++) {
    int is_dir = 0;
    if (!safe_entry_name(z->ent[i].name, &is_dir)) {
      perr(err, err_sz, "unsafe or forbidden archive entry: %.160s",
           z->ent[i].name);
      goto fail;
    }
    if (z->ent[i].size > PKG_MAX_FILE_BYTES) {
      perr(err, err_sz, "entry too large: %.160s", z->ent[i].name);
      goto fail;
    }
    total += z->ent[i].size;
    if (total > PKG_MAX_TOTAL_BYTES) {
      perr(err, err_sz, "archive expands beyond limit");
      goto fail;
    }
    for (int j = 0; j < i; j++) {
      if (ci_equal(z->ent[i].name, z->ent[j].name)) {
        perr(err, err_sz, "duplicate archive entry: %.160s",
             z->ent[i].name);
        goto fail;
      }
    }
  }
  {
    cJSON *root = NULL;
    char *text = NULL;
    size_t tlen = 0;
    if (zip_read_text(z, "hmpk.json", &text, &tlen, PKG_MAX_MANIFEST, err,
                      err_sz) != 0)
      goto fail;
    root = cJSON_Parse(text);
    free(text);
    if (!root) {
      perr(err, err_sz, "hmpk.json is not valid JSON");
      goto fail;
    }
    if (validate_manifest(root, err, err_sz) != 0) {
      cJSON_Delete(root);
      goto fail;
    }
    if (validate_refs(root, z, err, err_sz) != 0) {
      cJSON_Delete(root);
      goto fail;
    }
    *root_out = root;
  }
  return 0;
fail:
  cst_forge_zip_close(z);
  memset(z, 0, sizeof(*z));
  return -1;
}

/* ── inspect JSON ───────────────────────────────────────────────────────── */

static const char *runtime_engine_of(const cJSON *root) {
  const cJSON *rt = cJSON_GetObjectItemCaseSensitive(root, "runtime");
  const char *e = rt ? jstr(rt, "engine") : NULL;
  return e && e[0] ? e : "lua";
}

static void add_manifest_summary(cJSON *o, cJSON *root, const cst_zip_t *z) {
  cJSON_AddStringToObject(o, "format", jstr(root, "format"));
  cJSON_AddStringToObject(o, "id", jstr(root, "id"));
  cJSON_AddStringToObject(o, "name", jstr(root, "name"));
  cJSON_AddStringToObject(o, "version", jstr(root, "version"));
  const char *v;
  if ((v = jstr(root, "description")))
    cJSON_AddStringToObject(o, "description", v);
  if ((v = jstr(root, "author")))
    cJSON_AddStringToObject(o, "author", v);
  if ((v = jstr(root, "license")))
    cJSON_AddStringToObject(o, "license", v);
  if ((v = jstr(root, "homepage")))
    cJSON_AddStringToObject(o, "homepage", v);
  if ((v = jstr(root, "min_hermit_version")))
    cJSON_AddStringToObject(o, "min_hermit_version", v);
  const cJSON *pl = cJSON_GetObjectItemCaseSensitive(root, "platforms");
  if (cJSON_IsArray(pl))
    cJSON_AddItemToObject(o, "platforms", cJSON_Duplicate(pl, 1));
  cJSON_AddNumberToObject(o, "hermit_api", 1);

  const cJSON *rt = cJSON_GetObjectItemCaseSensitive(root, "runtime");
  cJSON *rj = cJSON_AddObjectToObject(o, "runtime");
  const char *engine = runtime_engine_of(root);
  cJSON_AddStringToObject(rj, "engine", engine);
  double d = 1;
  if (rt)
    (void)is_num(rt, "api_version", &d);
  cJSON_AddNumberToObject(rj, "api_version", d);
  const char *entry = rt ? jstr(rt, "entry") : NULL;
  if (entry)
    cJSON_AddStringToObject(rj, "entry", entry);
  d = 5000;
  if (rt)
    (void)is_num(rt, "timeout_ms", &d);
  cJSON_AddNumberToObject(rj, "timeout_ms", d);
  double mem = 32;
  if (rt)
    (void)is_num(rt, "memory_mb", &mem);
  cJSON_AddNumberToObject(rj, "memory_mb", mem);
  double budget = 20000000;
  if (rt)
    (void)is_num(rt, "instruction_budget", &budget);
  cJSON_AddNumberToObject(rj, "instruction_budget", budget);
  cst_ext_lua_register();
  cJSON_AddBoolToObject(rj, "available",
                        cst_ext_runtime_find(engine) != NULL);

  const cJSON *perms = cJSON_GetObjectItemCaseSensitive(root, "permissions");
  cJSON *pa = cJSON_AddArrayToObject(o, "permissions");
  const cJSON *it = NULL;
  cJSON_ArrayForEach(it, perms) {
    const cJSON *pp = it;
    if (z && cJSON_IsString(it)) {
      /* copy each string */
    }
    if (cJSON_IsString(pp))
      cJSON_AddItemToArray(pa, cJSON_CreateString(pp->valuestring));
  }

  const cJSON *contrib = cJSON_GetObjectItemCaseSensitive(root, "contributes");
  cJSON *cj = cJSON_AddObjectToObject(o, "contributes");
  cJSON *arr = cJSON_AddArrayToObject(cj, "tools");
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "tools")) {
    cJSON *e = cJSON_CreateObject();
    const char *tn = jstr(it, "name");
    cJSON_AddStringToObject(e, "name", tn ? tn : "");
    const char *td = jstr(it, "description");
    if (td)
      cJSON_AddStringToObject(e, "description", td);
    const char *tp = jstr(it, "perm");
    cJSON_AddStringToObject(e, "perm", tp ? tp : "shell");
    const char *th = jstr(it, "handler");
    if (th)
      cJSON_AddStringToObject(e, "handler", th);
    cJSON_AddItemToArray(arr, e);
  }
  arr = cJSON_AddArrayToObject(cj, "skills");
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "skills")) {
    if (cJSON_IsString(it))
      cJSON_AddItemToArray(arr, cJSON_CreateString(it->valuestring));
  }
  arr = cJSON_AddArrayToObject(cj, "hooks");
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "hooks")) {
    cJSON *e = cJSON_CreateObject();
    const char *ev = jstr(it, "event");
    const char *hd = jstr(it, "handler");
    cJSON_AddStringToObject(e, "event", ev ? ev : "");
    cJSON_AddStringToObject(e, "handler", hd ? hd : "");
    double pr = 0;
    if (is_num(it, "priority", &pr))
      cJSON_AddNumberToObject(e, "priority", pr);
    cJSON_AddItemToArray(arr, e);
  }
  arr = cJSON_AddArrayToObject(cj, "prompts");
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "prompts")) {
    cJSON *e = cJSON_CreateObject();
    const char *pi = jstr(it, "id");
    const char *pm = jstr(it, "mode");
    const char *pf = jstr(it, "file");
    const char *pt = jstr(it, "text");
    cJSON_AddStringToObject(e, "id", pi ? pi : "");
    if (pm)
      cJSON_AddStringToObject(e, "mode", pm);
    if (pf)
      cJSON_AddStringToObject(e, "file", pf);
    if (pt)
      cJSON_AddNumberToObject(e, "text_len", (double)strlen(pt));
    double ord = 100;
    (void)is_num(it, "order", &ord);
    cJSON_AddNumberToObject(e, "order", ord);
    const char *pos = jstr(it, "position");
    if (pos)
      cJSON_AddStringToObject(e, "position", pos);
    cJSON_AddItemToArray(arr, e);
  }
  arr = cJSON_AddArrayToObject(cj, "modes");
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "modes")) {
    cJSON *e = cJSON_CreateObject();
    const char *mid = jstr(it, "id");
    const char *ml = jstr(it, "label");
    const char *md = jstr(it, "description");
    const char *mpf = jstr(it, "prompt_file");
    const char *mp = jstr(it, "prompt");
    cJSON_AddStringToObject(e, "id", mid ? mid : "");
    cJSON_AddStringToObject(e, "label", ml ? ml : (mid ? mid : ""));
    if (md)
      cJSON_AddStringToObject(e, "description", md);
    if (mpf)
      cJSON_AddStringToObject(e, "prompt_file", mpf);
    if (mp)
      cJSON_AddBoolToObject(e, "has_prompt", 1);
    double ms = 0;
    if (is_num(it, "max_steps", &ms))
      cJSON_AddNumberToObject(e, "max_steps", ms);
    const char *al = jstr(it, "tools_allow");
    const char *dn = jstr(it, "tools_deny");
    if (al)
      cJSON_AddStringToObject(e, "tools_allow", al);
    if (dn)
      cJSON_AddStringToObject(e, "tools_deny", dn);
    cJSON_AddItemToArray(arr, e);
  }
  arr = cJSON_AddArrayToObject(cj, "commands");
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "commands")) {
    cJSON *e = cJSON_CreateObject();
    const char *cn = jstr(it, "name");
    const char *cd = jstr(it, "description");
    const char *ch = jstr(it, "handler");
    cJSON_AddStringToObject(e, "name", cn ? cn : "");
    if (cd)
      cJSON_AddStringToObject(e, "description", cd);
    if (ch)
      cJSON_AddStringToObject(e, "handler", ch);
    cJSON_AddItemToArray(arr, e);
  }
  arr = cJSON_AddArrayToObject(cj, "settings");
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "settings")) {
    cJSON *e = cJSON_CreateObject();
    const char *sk = jstr(it, "key");
    const char *st = jstr(it, "type");
    const char *sd = jstr(it, "description");
    cJSON_AddStringToObject(e, "key", sk ? sk : "");
    if (st)
      cJSON_AddStringToObject(e, "type", st);
    if (sd)
      cJSON_AddStringToObject(e, "description", sd);
    const cJSON *def = cJSON_GetObjectItemCaseSensitive(it, "default");
    if (def)
      cJSON_AddItemToObject(e, "default", cJSON_Duplicate(def, 1));
    cJSON_AddItemToArray(arr, e);
  }
}

static void add_conflicts(cJSON *o, cJSON *root) {
  cJSON *arr = cJSON_AddArrayToObject(o, "conflicts");
  const cJSON *contrib = cJSON_GetObjectItemCaseSensitive(root, "contributes");
  if (!contrib)
    return;
  const cJSON *it = NULL;
  int tool_override = manifest_has_override(root, "tool.override");
  int mode_override = manifest_has_override(root, "mode.override");
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "tools")) {
    const char *name = jstr(it, "name");
    if (!name)
      continue;
    const cst_tool_def_t *d = cst_tool_find(name);
    if (d) {
      int ov = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(it, "override"));
      if (!ov || !tool_override) {
        char msg[160];
        snprintf(msg, sizeof(msg), "tool '%s' already exists", name);
        cJSON_AddItemToArray(arr, cJSON_CreateString(msg));
      }
    }
  }
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "modes")) {
    const char *id = jstr(it, "id");
    if (!id)
      continue;
    if (cst_modes_find(id)) {
      int ov = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(it, "override"));
      if (!ov || !mode_override) {
        char msg[160];
        snprintf(msg, sizeof(msg), "mode '%s' already exists", id);
        cJSON_AddItemToArray(arr, cJSON_CreateString(msg));
      }
    }
  }
}

char *cst_pkg_inspect_json(const unsigned char *data, size_t len, char *err,
                           size_t err_sz) {
  cJSON *root = NULL;
  cst_zip_t z;
  char sha[65] = "";
  if (open_archive(data, len, &root, &z, sha, err, err_sz) != 0)
    return NULL;
  cJSON *o = cJSON_CreateObject();
  cJSON_AddBoolToObject(o, "ok", 1);
  add_manifest_summary(o, root, &z);
  add_conflicts(o, root);
  cJSON_AddStringToObject(o, "sha256", sha);
  cJSON_AddNumberToObject(o, "size", (double)len);
  char *s = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  cJSON_Delete(root);
  cst_forge_zip_close(&z);
  return s;
}

char *cst_pkg_inspect_file_json(const char *path, char *err, size_t err_sz) {
  unsigned char *buf = NULL;
  size_t len = 0;
  if (read_file_bytes(path, &buf, &len, CST_PKG_MAX_BYTES, err, err_sz) != 0)
    return NULL;
  char *out = cst_pkg_inspect_json(buf, len, err, err_sz);
  free(buf);
  return out;
}

int cst_pkg_validate(const unsigned char *data, size_t len, char *sha256_out,
                     char *err, size_t err_sz) {
  cJSON *root = NULL;
  cst_zip_t z;
  char sha[65] = "";
  if (open_archive(data, len, &root, &z, sha, err, err_sz) != 0)
    return -1;
  if (sha256_out)
    memcpy(sha256_out, sha, 65);
  cJSON_Delete(root);
  cst_forge_zip_close(&z);
  return 0;
}

/* ── extraction / install ───────────────────────────────────────────────── */

static int extract_archive(const cst_zip_t *z, const char *dest, char *err,
                           size_t err_sz) {
  if (os_mkdir_p(dest, 0700) != 0) {
    perr(err, err_sz, "cannot create %.160s", dest);
    return -1;
  }
  for (int i = 0; i < z->n; i++) {
    const cst_zip_ent_t *e = &z->ent[i];
    size_t en = strlen(e->name);
    if (en && e->name[en - 1] == '/')
      continue;
    char full[OS_PATH_MAX];
    if (os_path_join(full, sizeof(full), dest, e->name) != 0) {
      perr(err, err_sz, "path too long");
      return -1;
    }
    cst_fbuf_t fb;
    cst_fbuf_init(&fb);
    char ferr[160] = "";
    if (cst_forge_zip_read(z, e, &fb, ferr, sizeof(ferr)) != 0) {
      cst_fbuf_free(&fb);
      perr(err, err_sz, "cannot extract %.160s: %s", e->name, ferr);
      return -1;
    }
    int rc = write_file_bytes(full, fb.p, fb.len, err, err_sz);
    cst_fbuf_free(&fb);
    if (rc != 0)
      return -1;
  }
  return 0;
}

static const char *pkg_dir_for(const char *id, char *out, size_t n) {
  char dir[OS_PATH_MAX];
  if (packages_dir(dir, sizeof(dir), 1) != 0)
    return NULL;
  if (os_path_join(out, n, dir, id) != 0)
    return NULL;
  return out;
}

int cst_pkg_install_bytes(const unsigned char *data, size_t len,
                          const char *origin, const char *expect_sha, int yes,
                          char *err, size_t err_sz) {
  if (!yes) {
    perr(err, err_sz, "confirmation required (--yes / {\"yes\":true})");
    return -1;
  }
  cJSON *root = NULL;
  cst_zip_t z;
  char sha[65] = "";
  if (open_archive(data, len, &root, &z, sha, err, err_sz) != 0)
    return -1;
  if (expect_sha && expect_sha[0] && !ci_equal(expect_sha, sha)) {
    perr(err, err_sz, "sha256 mismatch");
    cJSON_Delete(root);
    cst_forge_zip_close(&z);
    return -1;
  }
  const char *id = jstr(root, "id");
  const char *name = jstr(root, "name");
  const char *version = jstr(root, "version");
  const char *description = jstr(root, "description");
  const char *author = jstr(root, "author");
  const char *homepage = jstr(root, "homepage");
  if (!valid_pkg_id(id) || !name || !version) {
    perr(err, err_sz, "invalid manifest");
    cJSON_Delete(root);
    cst_forge_zip_close(&z);
    return -1;
  }
  char pdir[OS_PATH_MAX], target[OS_PATH_MAX], staging[OS_PATH_MAX],
      backup[OS_PATH_MAX];
  if (pkg_dir_for(id, target, sizeof(target)) == NULL ||
      packages_dir(pdir, sizeof(pdir), 1) != 0) {
    perr(err, err_sz, "config directory unavailable");
    cJSON_Delete(root);
    cst_forge_zip_close(&z);
    return -1;
  }
  {
    char tmp[96];
    snprintf(tmp, sizeof(tmp), ".staging-%.63s", id);
    os_path_join(staging, sizeof(staging), pdir, tmp);
    snprintf(tmp, sizeof(tmp), ".backup-%.63s", id);
    os_path_join(backup, sizeof(backup), pdir, tmp);
  }
  remove_tree(staging);
  if (extract_archive(&z, staging, err, err_sz) != 0) {
    remove_tree(staging);
    cJSON_Delete(root);
    cst_forge_zip_close(&z);
    return -1;
  }
  os_stat_t st;
  if (os_lstat(target, &st) == 0) {
    remove_tree(backup);
    if (os_rename_replace(target, backup) != 0) {
      perr(err, err_sz, "cannot back up existing package");
      remove_tree(staging);
      cJSON_Delete(root);
      cst_forge_zip_close(&z);
      return -1;
    }
  }
  if (os_rename_replace(staging, target) != 0) {
    perr(err, err_sz, "cannot install package directory");
    if (os_lstat(backup, &st) == 0)
      os_rename_replace(backup, target);
    remove_tree(staging);
    cJSON_Delete(root);
    cst_forge_zip_close(&z);
    return -1;
  }
  pkg_reg_t arr[CST_PKG_MAX];
  int n = reg_load(arr, CST_PKG_MAX);
  int idx = reg_find(arr, n, id);
  if (idx < 0) {
    if (n >= CST_PKG_MAX) {
      perr(err, err_sz, "too many installed packages");
      remove_tree(target);
      cJSON_Delete(root);
      cst_forge_zip_close(&z);
      return -1;
    }
    idx = n++;
  }
  memset(&arr[idx], 0, sizeof(arr[idx]));
  snprintf(arr[idx].id, sizeof(arr[idx].id), "%s", id);
  snprintf(arr[idx].name, sizeof(arr[idx].name), "%s", name);
  snprintf(arr[idx].version, sizeof(arr[idx].version), "%s", version);
  if (description)
    snprintf(arr[idx].description, sizeof(arr[idx].description), "%s",
             description);
  if (author)
    snprintf(arr[idx].author, sizeof(arr[idx].author), "%s", author);
  if (homepage)
    snprintf(arr[idx].homepage, sizeof(arr[idx].homepage), "%s", homepage);
  if (origin)
    snprintf(arr[idx].origin, sizeof(arr[idx].origin), "%s", origin);
  memcpy(arr[idx].sha256, sha, 65);
  iso_now(arr[idx].installed_at, sizeof(arr[idx].installed_at));
  arr[idx].enabled = 1;
  if (reg_save(arr, n, err, err_sz) != 0) {
    remove_tree(target);
    cJSON_Delete(root);
    cst_forge_zip_close(&z);
    return -1;
  }
  cJSON_Delete(root);
  cst_forge_zip_close(&z);
  return 0;
}

int cst_pkg_install_file(const char *path, const char *expect_sha, int yes,
                         char *err, size_t err_sz) {
  unsigned char *buf = NULL;
  size_t len = 0;
  if (read_file_bytes(path, &buf, &len, CST_PKG_MAX_BYTES, err, err_sz) != 0)
    return -1;
  int rc = cst_pkg_install_bytes(buf, len, path, expect_sha, yes, err, err_sz);
  free(buf);
  return rc;
}

int cst_pkg_list(cst_pkg_info_t *out, int max) {
  pkg_reg_t arr[CST_PKG_MAX];
  int n = reg_load(arr, CST_PKG_MAX);
  int k = 0;
  for (int i = 0; i < n && k < max; i++) {
    cst_pkg_info_t *o = &out[k];
    memset(o, 0, sizeof(*o));
    snprintf(o->id, sizeof(o->id), "%.63s", arr[i].id);
    snprintf(o->name, sizeof(o->name), "%.127s", arr[i].name);
    snprintf(o->version, sizeof(o->version), "%.31s", arr[i].version);
    snprintf(o->description, sizeof(o->description), "%.399s",
             arr[i].description);
    snprintf(o->author, sizeof(o->author), "%.95s", arr[i].author);
    snprintf(o->homepage, sizeof(o->homepage), "%.255s", arr[i].homepage);
    snprintf(o->origin, sizeof(o->origin), "%.511s", arr[i].origin);
    snprintf(o->sha256, sizeof(o->sha256), "%.64s", arr[i].sha256);
    snprintf(o->installed_at, sizeof(o->installed_at), "%.31s",
             arr[i].installed_at);
    o->enabled = arr[i].enabled;
    pkg_dir_for(arr[i].id, o->dir, sizeof(o->dir));
    k++;
  }
  return k;
}

static char *read_installed_json(const char *id, char *err, size_t err_sz) {
  pkg_reg_t arr[CST_PKG_MAX];
  int n = reg_load(arr, CST_PKG_MAX);
  int idx = reg_find(arr, n, id);
  if (idx < 0) {
    perr(err, err_sz, "no such package: %.80s", id ? id : "");
    return NULL;
  }
  char dir[OS_PATH_MAX], mpath[OS_PATH_MAX];
  if (pkg_dir_for(arr[idx].id, dir, sizeof(dir)) == NULL ||
      os_path_join(mpath, sizeof(mpath), dir, "hmpk.json") != 0) {
    perr(err, err_sz, "package directory unavailable");
    return NULL;
  }
  unsigned char *buf = NULL;
  size_t len = 0;
  if (read_file_bytes(mpath, &buf, &len, PKG_MAX_MANIFEST, err, err_sz) != 0)
    return NULL;
  cJSON *root = cJSON_Parse((char *)buf);
  free(buf);
  if (!root) {
    perr(err, err_sz, "package manifest is unreadable");
    return NULL;
  }
  cJSON *o = cJSON_CreateObject();
  add_manifest_summary(o, root, NULL);
  cJSON_AddBoolToObject(o, "installed", 1);
  cJSON_AddBoolToObject(o, "enabled", arr[idx].enabled);
  cJSON_AddStringToObject(o, "dir", dir);
  if (arr[idx].origin[0])
    cJSON_AddStringToObject(o, "origin", arr[idx].origin);
  if (arr[idx].sha256[0])
    cJSON_AddStringToObject(o, "sha256", arr[idx].sha256);
  if (arr[idx].installed_at[0])
    cJSON_AddStringToObject(o, "installed_at", arr[idx].installed_at);
  cJSON_AddNumberToObject(o, "permissions_count",
                          cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(
                              o, "permissions")));
  for (int i = 0; i < g_nloaded; i++) {
    if (strcmp(g_loaded[i].id, id) == 0) {
      cJSON_AddBoolToObject(o, "loaded", 1);
      if (g_loaded[i].load_error[0])
        cJSON_AddStringToObject(o, "load_error", g_loaded[i].load_error);
      if (g_loaded[i].hook_error[0])
        cJSON_AddStringToObject(o, "hook_error", g_loaded[i].hook_error);
      break;
    }
  }
  cJSON_Delete(root);
  char *s = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  return s;
}

char *cst_pkg_get_json(const char *id, char *err, size_t err_sz) {
  return read_installed_json(id, err, err_sz);
}

char *cst_pkg_list_json(void) {
  pkg_reg_t arr[CST_PKG_MAX];
  int n = reg_load(arr, CST_PKG_MAX);
  cJSON *a = cJSON_CreateArray();
  for (int i = 0; i < n; i++) {
    char err[160] = "";
    char *js = read_installed_json(arr[i].id, err, sizeof(err));
    cJSON *o = js ? cJSON_Parse(js) : NULL;
    free(js);
    if (!o) {
      o = cJSON_CreateObject();
      cJSON_AddStringToObject(o, "id", arr[i].id);
      cJSON_AddStringToObject(o, "name", arr[i].name);
      cJSON_AddStringToObject(o, "version", arr[i].version);
      cJSON_AddStringToObject(o, "error", err);
    }
    cJSON_AddItemToArray(a, o);
  }
  char *s = cJSON_PrintUnformatted(a);
  cJSON_Delete(a);
  return s;
}

int cst_pkg_enable(const char *id, int on, char *err, size_t err_sz) {
  if (!valid_pkg_id(id)) {
    perr(err, err_sz, "invalid package id");
    return -1;
  }
  pkg_reg_t arr[CST_PKG_MAX];
  int n = reg_load(arr, CST_PKG_MAX);
  int idx = reg_find(arr, n, id);
  if (idx < 0) {
    perr(err, err_sz, "no such package: %.80s", id);
    return -1;
  }
  arr[idx].enabled = on ? 1 : 0;
  return reg_save(arr, n, err, err_sz);
}

int cst_pkg_remove(const char *id, int purge, char *err, size_t err_sz) {
  if (!valid_pkg_id(id)) {
    perr(err, err_sz, "invalid package id");
    return -1;
  }
  pkg_reg_t arr[CST_PKG_MAX];
  int n = reg_load(arr, CST_PKG_MAX);
  int idx = reg_find(arr, n, id);
  if (idx < 0) {
    perr(err, err_sz, "no such package: %.80s", id);
    return -1;
  }
  char dir[OS_PATH_MAX];
  if (pkg_dir_for(id, dir, sizeof(dir)) != NULL)
    remove_tree(dir);
  char backup[OS_PATH_MAX], pdir[OS_PATH_MAX];
  if (packages_dir(pdir, sizeof(pdir), 0) == 0) {
    char tmp[96];
    snprintf(tmp, sizeof(tmp), ".backup-%.63s", id);
    os_path_join(backup, sizeof(backup), pdir, tmp);
    remove_tree(backup);
    if (purge) {
      char sfile[OS_PATH_MAX];
      if (settings_path(id, sfile, sizeof(sfile)) == 0)
        remove(sfile);
    }
  }
  for (int i = idx; i < n - 1; i++)
    arr[i] = arr[i + 1];
  n--;
  return reg_save(arr, n, err, err_sz);
}

/* ── host callbacks (package sandbox -> core capabilities) ──────────────── */

static loaded_pkg_t *host_lp(void *ud) { return (loaded_pkg_t *)ud; }

static int hp_has_perm(void *ud, const char *perm) {
  loaded_pkg_t *lp = host_lp(ud);
  if (!lp || !lp->root || !perm)
    return 0;
  return manifest_has_base(lp->root, perm);
}

static const char *fs_root_for(loaded_pkg_t *lp, const char *base) {
  char pb[64];
  snprintf(pb, sizeof(pb), "%s:package", base);
  if (manifest_has_perm_exact(lp->root, pb))
    return lp->rt.dir;
  return lp->workspace;
}

static int hp_fs_read(void *ud, const char *rel, char **out, size_t *out_len,
                      char *err, size_t err_sz) {
  loaded_pkg_t *lp = host_lp(ud);
  *out = NULL;
  *out_len = 0;
  if (!lp || !manifest_has_base(lp->root, "fs.read")) {
    perr(err, err_sz, "permission denied: fs.read");
    return -1;
  }
  char full[OS_PATH_MAX];
  if (join_under(fs_root_for(lp, "fs.read"), rel, full, sizeof(full), 0, err,
                 err_sz) != 0)
    return -1;
  unsigned char *buf = NULL;
  size_t len = 0;
  if (read_file_bytes(full, &buf, &len, 4u * 1024u * 1024u, err, err_sz) != 0)
    return -1;
  *out = (char *)buf;
  *out_len = len;
  return 0;
}

static int hp_fs_write(void *ud, const char *rel, const char *data, size_t len,
                       char *err, size_t err_sz) {
  loaded_pkg_t *lp = host_lp(ud);
  if (!lp || !manifest_has_base(lp->root, "fs.write")) {
    perr(err, err_sz, "permission denied: fs.write");
    return -1;
  }
  if (!safe_rel_path(rel, 0)) {
    perr(err, err_sz, "unsafe path: %.160s", rel ? rel : "");
    return -1;
  }
  char full[OS_PATH_MAX];
  if (join_under(fs_root_for(lp, "fs.write"), rel, full, sizeof(full), 0, err,
                 err_sz) != 0)
    return -1;
  if (len > 8u * 1024u * 1024u) {
    perr(err, err_sz, "write too large");
    return -1;
  }
  return write_file_bytes(full, data, len, err, err_sz);
}

static int hp_fs_list(void *ud, const char *rel, char **out_json, char *err,
                      size_t err_sz) {
  loaded_pkg_t *lp = host_lp(ud);
  *out_json = NULL;
  if (!lp || !manifest_has_base(lp->root, "fs.read")) {
    perr(err, err_sz, "permission denied: fs.read");
    return -1;
  }
  char full[OS_PATH_MAX];
  if (join_under(fs_root_for(lp, "fs.read"), rel ? rel : "", full,
                 sizeof(full), 1, err, err_sz) != 0)
    return -1;
  os_dir_t *d = os_dir_open(full);
  if (!d) {
    perr(err, err_sz, "cannot list %.160s", rel ? rel : ".");
    return -1;
  }
  cJSON *a = cJSON_CreateArray();
  const os_dirent_t *e;
  while ((e = os_dir_next(d)) != NULL) {
    if (e->is_dir) {
      char name[300];
      snprintf(name, sizeof(name), "%s/", e->name);
      cJSON_AddItemToArray(a, cJSON_CreateString(name));
    } else {
      cJSON_AddItemToArray(a, cJSON_CreateString(e->name));
    }
  }
  os_dir_close(d);
  *out_json = cJSON_PrintUnformatted(a);
  cJSON_Delete(a);
  return 0;
}

static int hp_log(void *ud, const char *msg) {
  loaded_pkg_t *lp = host_lp(ud);
  if (!lp || !msg)
    return 0;
  size_t n = strlen(msg);
  if (lp->log_len + n + 2 >= sizeof(lp->log_buf))
    return 0;
  if (lp->log_len)
    lp->log_buf[lp->log_len++] = '\n';
  memcpy(lp->log_buf + lp->log_len, msg, n);
  lp->log_len += n;
  lp->log_buf[lp->log_len] = 0;
  return 0;
}

static int hp_settings_get(void *ud, const char *key, char **out_json,
                           char *err, size_t err_sz) {
  loaded_pkg_t *lp = host_lp(ud);
  *out_json = NULL;
  char path[OS_PATH_MAX];
  if (!lp || settings_path(lp->id, path, sizeof(path)) != 0) {
    perr(err, err_sz, "settings unavailable");
    return -1;
  }
  unsigned char *buf = NULL;
  size_t len = 0;
  char rerr[160] = "";
  if (read_file_bytes(path, &buf, &len, PKG_SETTINGS_FILE_MAX, rerr,
                      sizeof(rerr)) != 0) {
    return 0; /* no settings yet */
  }
  cJSON *root = cJSON_Parse((char *)buf);
  free(buf);
  if (!cJSON_IsObject(root)) {
    cJSON_Delete(root);
    return 0;
  }
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(root, key);
  if (v)
    *out_json = cJSON_PrintUnformatted(v);
  cJSON_Delete(root);
  return 0;
}

static int hp_settings_set(void *ud, const char *key, const char *value_json,
                           char *err, size_t err_sz) {
  loaded_pkg_t *lp = host_lp(ud);
  if (!lp || !key || !key[0]) {
    perr(err, err_sz, "invalid setting key");
    return -1;
  }
  if (strlen(key) > 64) {
    perr(err, err_sz, "setting key too long");
    return -1;
  }
  char path[OS_PATH_MAX];
  if (settings_path(lp->id, path, sizeof(path)) != 0) {
    perr(err, err_sz, "settings unavailable");
    return -1;
  }
  cJSON *root = NULL;
  unsigned char *buf = NULL;
  size_t len = 0;
  char rerr[160] = "";
  if (read_file_bytes(path, &buf, &len, PKG_SETTINGS_FILE_MAX, rerr,
                      sizeof(rerr)) == 0) {
    root = cJSON_Parse((char *)buf);
    free(buf);
  }
  if (!cJSON_IsObject(root)) {
    cJSON_Delete(root);
    root = cJSON_CreateObject();
  }
  cJSON *val = cJSON_Parse(value_json ? value_json : "null");
  if (!val)
    val = cJSON_CreateNull();
  cJSON_DeleteItemFromObjectCaseSensitive(root, key);
  cJSON_AddItemToObject(root, key, val);
  char *s = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!s) {
    perr(err, err_sz, "out of memory");
    return -1;
  }
  int rc = write_file_atomic(path, s, strlen(s), err, err_sz);
  free(s);
  return rc;
}

static int hp_tools_list(void *ud, char **out_json, char *err, size_t err_sz) {
  (void)ud;
  (void)err;
  (void)err_sz;
  cJSON *a = cJSON_CreateArray();
  int n = cst_tool_count();
  for (int i = 0; i < n; i++) {
    const cst_tool_def_t *t = cst_tool_at(i);
    if (t && t->name)
      cJSON_AddItemToArray(a, cJSON_CreateString(t->name));
  }
  *out_json = cJSON_PrintUnformatted(a);
  cJSON_Delete(a);
  return 0;
}

static int hp_tools_call(void *ud, const char *tool, const char *args_json,
                         char **out, int *exit_code, char *err,
                         size_t err_sz) {
  loaded_pkg_t *lp = host_lp(ud);
  *out = NULL;
  if (exit_code)
    *exit_code = 0;
  if (!lp || !manifest_has_base(lp->root, "tools.invoke")) {
    perr(err, err_sz, "permission denied: tools.invoke");
    return -1;
  }
  const cst_tool_def_t *def = cst_tool_find(tool);
  if (!def) {
    perr(err, err_sz, "unknown tool: %.64s", tool ? tool : "");
    return -1;
  }
  if (def->owner && strncmp(def->owner, "package:", 8) == 0) {
    perr(err, err_sz, "tools.call cannot invoke package tools");
    return -1;
  }
  ctl_tool_call_t call;
  memset(&call, 0, sizeof(call));
  if (cst_tool_call_from_native(&call, "pkg", tool,
                                args_json && args_json[0] ? args_json
                                                          : "{}") != 0) {
    perr(err, err_sz, "invalid tool arguments");
    return -1;
  }
  cst_tool_ctx_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.workspace_root = lp->workspace;
  cst_tool_result_t res;
  memset(&res, 0, sizeof(res));
  cst_tool_run(&ctx, &call, &res);
  *out = res.out ? res.out : strdup("");
  if (exit_code)
    *exit_code = res.exit_code;
  res.out = NULL;
  cst_tool_result_free(&res);
  cst_tool_call_clear(&call);
  return 0;
}

static int hp_shell_exec(void *ud, const char *cmd, char **out,
                         int *exit_code, char *err, size_t err_sz) {
  loaded_pkg_t *lp = host_lp(ud);
  *out = NULL;
  if (!lp || !manifest_has_base(lp->root, "proc.exec")) {
    perr(err, err_sz, "permission denied: proc.exec");
    return -1;
  }
  os_run_result_t r;
  memset(&r, 0, sizeof(r));
  if (os_run_shell_c(lp->workspace, cmd, 256u * 1024u, &r) != 0) {
    perr(err, err_sz, "cannot start shell");
    return -1;
  }
  if (!r.out)
    r.out = strdup("");
  *out = r.out;
  if (exit_code)
    *exit_code = r.exit_code;
  return 0;
}

static int host_matches(const char *pattern, const char *host) {
  if (!pattern || !host)
    return 0;
  if (strcmp(pattern, "*") == 0)
    return 1;
  size_t pl = strlen(pattern);
  if (pl > 2 && strncmp(pattern, "*.", 2) == 0) {
    size_t hl = strlen(host);
    size_t sl = pl - 1; /* ".example.com" */
    if (hl > sl && ci_equal(host + hl - sl, pattern + 1))
      return 1;
    return 0;
  }
  /* strip an optional :port from the pattern */
  char buf[256];
  size_t n = 0;
  while (pattern[n] && pattern[n] != ':') {
    if (n + 1 >= sizeof(buf))
      return 0; /* a host pattern longer than any valid hostname */
    buf[n] = pattern[n];
    n++;
  }
  buf[n] = '\0';
  return ci_equal(buf, host);
}

static int manifest_allows_url(const cJSON *root, const char *url) {
  if (!url)
    return 0;
  const char *p = strstr(url, "://");
  if (!p)
    return 0;
  p += 3;
  size_t n = 0;
  while (p[n] && p[n] != '/' && p[n] != ':' && p[n] != '?' && p[n] != '#')
    n++;
  if (!n || n >= 256)
    return 0;
  char host[256];
  memcpy(host, p, n);
  host[n] = 0;
  const cJSON *ps = cJSON_GetObjectItemCaseSensitive(root, "permissions");
  const cJSON *it;
  cJSON_ArrayForEach(it, ps) {
    if (cJSON_IsString(it) && it->valuestring &&
        strncmp(it->valuestring, "net:", 4) == 0 &&
        host_matches(it->valuestring + 4, host))
      return 1;
  }
  return 0;
}

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
  int overflow;
} netbuf_t;

static size_t net_write(char *p, size_t sz, size_t n, void *ud) {
  netbuf_t *b = ud;
  size_t len = sz * n;
  if (b->overflow)
    return 0;
  if (b->len + len > 1024u * 1024u) {
    b->overflow = 1;
    return 0;
  }
  if (b->len + len + 1 > b->cap) {
    size_t want = b->cap ? b->cap * 2 : 4096;
    while (want < b->len + len + 1)
      want *= 2;
    char *nb = realloc(b->buf, want);
    if (!nb) {
      b->overflow = 1;
      return 0;
    }
    b->buf = nb;
    b->cap = want;
  }
  memcpy(b->buf + b->len, p, len);
  b->len += len;
  b->buf[b->len] = 0;
  return len;
}

static int hp_net_request(void *ud, const char *method, const char *url,
                          const char *body, char **out, long *status, char *err,
                          size_t err_sz) {
  loaded_pkg_t *lp = host_lp(ud);
  *out = NULL;
  if (status)
    *status = 0;
  if (!lp || !manifest_allows_url(lp->root, url)) {
    perr(err, err_sz, "permission denied: net:%.100s",
         url ? url : "");
    return -1;
  }
  if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
    perr(err, err_sz, "only http/https URLs are allowed");
    return -1;
  }
  CURL *curl = curl_easy_init();
  if (!curl) {
    perr(err, err_sz, "curl init failed");
    return -1;
  }
  netbuf_t nb;
  memset(&nb, 0, sizeof(nb));
  char errbuf[CURL_ERROR_SIZE];
  errbuf[0] = 0;
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, net_write);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &nb);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "hermit/1.5 package");
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
  if (method && strcmp(method, "POST") == 0) {
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body ? body : "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(body ? body : ""));
  }
  CURLcode rc = curl_easy_perform(curl);
  long code = 0;
  if (rc == CURLE_OK)
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
  curl_easy_cleanup(curl);
  if (rc != CURLE_OK) {
    perr(err, err_sz, "request failed: %s",
         errbuf[0] ? errbuf : curl_easy_strerror(rc));
    free(nb.buf);
    return -1;
  }
  if (!nb.buf)
    nb.buf = strdup("");
  *out = nb.buf;
  if (status)
    *status = code;
  return 0;
}

static int hp_modes_list(void *ud, char **out_json, char *err, size_t err_sz) {
  (void)ud;
  (void)err;
  (void)err_sz;
  *out_json = cst_modes_json();
  return *out_json ? 0 : -1;
}

static int hp_modes_get(void *ud, const char *id, char **out_json, char *err,
                        size_t err_sz) {
  (void)ud;
  *out_json = NULL;
  const cst_mode_info_t *m = cst_modes_find(id);
  if (!m) {
    perr(err, err_sz, "unknown mode: %.64s", id ? id : "");
    return -1;
  }
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "id", m->id);
  cJSON_AddStringToObject(o, "label", m->label);
  cJSON_AddStringToObject(o, "description", m->desc);
  cJSON_AddStringToObject(o, "source", m->source);
  cJSON_AddBoolToObject(o, "builtin", m->builtin);
  if (m->max_steps)
    cJSON_AddNumberToObject(o, "max_steps", (double)m->max_steps);
  if (m->tools_allow[0])
    cJSON_AddStringToObject(o, "tools_allow", m->tools_allow);
  if (m->tools_deny[0])
    cJSON_AddStringToObject(o, "tools_deny", m->tools_deny);
  *out_json = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  return *out_json ? 0 : -1;
}

static int hp_session_info(void *ud, char **out_json, char *err,
                           size_t err_sz) {
  loaded_pkg_t *lp = host_lp(ud);
  (void)err;
  (void)err_sz;
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "workspace", lp ? lp->workspace : "");
  if (lp) {
    cJSON_AddStringToObject(o, "package", lp->id);
    cJSON_AddStringToObject(o, "version", lp->version);
  }
  cJSON_AddStringToObject(o, "engine", "lua");
  cJSON_AddNumberToObject(o, "api", 1);
  *out_json = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  return *out_json ? 0 : -1;
}

static void setup_host(loaded_pkg_t *lp) {
  memset(&lp->host, 0, sizeof(lp->host));
  lp->host.ud = lp;
  lp->host.has_perm = hp_has_perm;
  lp->host.fs_read = hp_fs_read;
  lp->host.fs_write = hp_fs_write;
  lp->host.fs_list = hp_fs_list;
  lp->host.log = hp_log;
  lp->host.settings_get = hp_settings_get;
  lp->host.settings_set = hp_settings_set;
  lp->host.tools_list = hp_tools_list;
  lp->host.tools_call = hp_tools_call;
  lp->host.shell_exec = hp_shell_exec;
  lp->host.net_request = hp_net_request;
  lp->host.modes_list = hp_modes_list;
  lp->host.modes_get = hp_modes_get;
  lp->host.session_info = hp_session_info;
  lp->host.workspace = lp->workspace;
}

/* ── package tool bridge ────────────────────────────────────────────────── */

static const char *lp_tool_handler(loaded_pkg_t *lp, const char *name) {
  for (int i = 0; i < lp->ntools; i++)
    if (strcmp(lp->tools[i].name, name) == 0)
      return lp->tools[i].handler;
  return NULL;
}

static int pkg_tool_run(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *call,
                        cst_tool_result_t *r, void *ud) {
  loaded_pkg_t *lp = ud;
  const char *handler = lp_tool_handler(lp, call->name);
  if (!handler) {
    r->out = strdup("error: package tool handler missing");
    r->out_len = r->out ? strlen(r->out) : 0;
    r->exit_code = 1;
    return 1;
  }
  const cst_tool_def_t *def = cst_tool_find(call->name);
  char *args = cst_tool_args_json(def, call);
  if (!args)
    args = strdup("{}");
  char err[240] = "";
  char *out = NULL;
  int code = 0;
  int rc = lp->rt_ready && lp->rt.rt
               ? lp->rt.rt->invoke_tool(&lp->rt, handler, args, &out, &code,
                                        err, sizeof(err))
               : -1;
  free(args);
  if (rc != 0) {
    char msg[320];
    snprintf(msg, sizeof(msg), "error: %.240s", err[0] ? err : "runtime error");
    free(out);
    r->out = strdup(msg);
    r->out_len = r->out ? strlen(r->out) : 0;
    r->exit_code = 1;
    if (lp->load_error[0] == 0)
      snprintf(lp->load_error, sizeof(lp->load_error), "%.200s", err);
    return 1;
  }
  r->out = out ? out : strdup("");
  r->out_len = r->out ? strlen(r->out) : 0;
  r->exit_code = code;
  (void)ctx;
  return code == 0 ? 0 : 1;
}

/* ── loading packages ───────────────────────────────────────────────────── */

static char *read_text_under(const char *root, const char *rel, size_t max_len,
                             char *err, size_t err_sz) {
  char full[OS_PATH_MAX];
  if (join_under(root, rel, full, sizeof(full), 0, err, err_sz) != 0)
    return NULL;
  unsigned char *buf = NULL;
  size_t len = 0;
  if (read_file_bytes(full, &buf, &len, max_len, err, err_sz) != 0)
    return NULL;
  if (len > max_len) {
    free(buf);
    perr(err, err_sz, "file too large");
    return NULL;
  }
  return (char *)buf;
}

static void pkg_add_error(loaded_pkg_t *lp, const char *msg) {
  if (!lp->load_error[0])
    snprintf(lp->load_error, sizeof(lp->load_error), "%.220s", msg);
}

static void load_one_package(const char *id, const char *workspace) {
  if (g_nloaded >= CST_PKG_MAX)
    return;
  loaded_pkg_t *lp = &g_loaded[g_nloaded];
  memset(lp, 0, sizeof(*lp));
  snprintf(lp->id, sizeof(lp->id), "%.63s", id);
  snprintf(lp->owner, sizeof(lp->owner), "package:%.63s", id);
  snprintf(lp->workspace, sizeof(lp->workspace), "%s",
           workspace && workspace[0] ? workspace : ".");
  char dir[OS_PATH_MAX];
  if (pkg_dir_for(id, dir, sizeof(dir)) == NULL) {
    pkg_add_error(lp, "package directory unavailable");
    g_nloaded++;
    return;
  }
  snprintf(lp->dir, sizeof(lp->dir), "%s", dir);
  char mpath[OS_PATH_MAX];
  if (os_path_join(mpath, sizeof(mpath), dir, "hmpk.json") != 0) {
    pkg_add_error(lp, "manifest path too long");
    g_nloaded++;
    return;
  }
  unsigned char *buf = NULL;
  size_t len = 0;
  char err[240] = "";
  if (read_file_bytes(mpath, &buf, &len, PKG_MAX_MANIFEST, err,
                      sizeof(err)) != 0) {
    pkg_add_error(lp, err);
    g_nloaded++;
    return;
  }
  cJSON *root = cJSON_Parse((char *)buf);
  free(buf);
  if (!root || validate_manifest(root, err, sizeof(err)) != 0) {
    pkg_add_error(lp, root ? err : "manifest is not valid JSON");
    cJSON_Delete(root);
    g_nloaded++;
    return;
  }
  lp->root = root;
  copy_jstr(lp->name, sizeof(lp->name),
            cJSON_GetObjectItemCaseSensitive(root, "name"));
  copy_jstr(lp->version, sizeof(lp->version),
            cJSON_GetObjectItemCaseSensitive(root, "version"));
  const cJSON *contrib = cJSON_GetObjectItemCaseSensitive(root, "contributes");
  const cJSON *rt = cJSON_GetObjectItemCaseSensitive(root, "runtime");
  const char *engine = rt ? jstr(rt, "engine") : NULL;
  if (!engine || !engine[0])
    engine = "lua";
  cst_ext_lua_register();
  const cst_ext_runtime_t *runtime = cst_ext_runtime_find(engine);

  /* Decide whether a script runtime is needed. */
  int needs = rt != NULL;
  const cJSON *it = NULL;
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "tools"))
    needs = 1;
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "hooks"))
    needs = 1;
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "commands"))
    needs = 1;
  lp->needs_runtime = needs;
  if (needs) {
    if (!runtime) {
      pkg_add_error(lp, "runtime engine is not available");
    } else {
      memset(&lp->rt, 0, sizeof(lp->rt));
      memcpy(lp->rt.id, lp->id, sizeof(lp->rt.id));
      memcpy(lp->rt.version, lp->version, sizeof(lp->rt.version));
      {
        size_t n = strlen(lp->dir);
        if (n >= sizeof(lp->rt.dir))
          n = sizeof(lp->rt.dir) - 1;
        memcpy(lp->rt.dir, lp->dir, n);
        lp->rt.dir[n] = '\0';
      }
      const char *entry = rt ? jstr(rt, "entry") : NULL;
      if (entry) {
        size_t n = strlen(entry);
        if (n >= sizeof(lp->rt.entry))
          n = sizeof(lp->rt.entry) - 1;
        memcpy(lp->rt.entry, entry, n);
        lp->rt.entry[n] = '\0';
      }
      double d = 0;
      lp->rt.timeout_ms =
          rt && is_num(rt, "timeout_ms", &d) ? (size_t)d : 5000;
      lp->rt.memory_mb = rt && is_num(rt, "memory_mb", &d) ? (size_t)d : 32;
      lp->rt.instruction_budget =
          rt && is_num(rt, "instruction_budget", &d) ? (long)d : 20000000L;
      lp->rt.host = &lp->host;
      lp->rt.rt = runtime;
      setup_host(lp);
      if (runtime->init(&lp->rt, err, sizeof(err)) != 0) {
        pkg_add_error(lp, err[0] ? err : "runtime init failed");
        lp->rt.rt = NULL;
      } else {
        lp->rt_ready = 1;
      }
    }
  } else {
    setup_host(lp);
  }

  /* Modes */
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "modes")) {
    const char *mid = jstr(it, "id");
    if (!valid_mode_id(mid))
      continue;
    cst_mode_info_t m;
    memset(&m, 0, sizeof(m));
    snprintf(m.id, sizeof(m.id), "%s", mid);
    const char *label = jstr(it, "label");
    snprintf(m.label, sizeof(m.label), "%s", label ? label : mid);
    const char *desc = jstr(it, "description");
    if (desc)
      snprintf(m.desc, sizeof(m.desc), "%s", desc);
    snprintf(m.source, sizeof(m.source), "package:%s", lp->id);
    double ms = 0;
    if (is_num(it, "max_steps", &ms))
      m.max_steps = (long)ms;
    const char *al = jstr(it, "tools_allow");
    const char *dn = jstr(it, "tools_deny");
    if (al)
      snprintf(m.tools_allow, sizeof(m.tools_allow), "%s", al);
    if (dn)
      snprintf(m.tools_deny, sizeof(m.tools_deny), "%s", dn);
    char *prompt = NULL;
    const char *inline_prompt = jstr(it, "prompt");
    const char *pf = jstr(it, "prompt_file");
    if (inline_prompt) {
      prompt = strdup(inline_prompt);
    } else if (pf && pf[0]) {
      char perr_[200] = "";
      prompt = read_text_under(lp->dir, pf, 65536, perr_, sizeof(perr_));
      if (!prompt) {
        char msg[220];
        snprintf(msg, sizeof(msg), "mode %s: %.160s", mid, perr_);
        pkg_add_error(lp, msg);
      }
    }
    m.prompt = prompt;
    if (cst_modes_register(&m) != 0) {
      char msg[200];
      snprintf(msg, sizeof(msg), "mode '%s' conflicts with an existing mode",
               mid);
      pkg_add_error(lp, msg);
    }
    free(prompt);
  }

  /* Tools */
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "tools")) {
    const char *name = jstr(it, "name");
    if (!valid_contrib_name(name)) {
      pkg_add_error(lp, "invalid tool name");
      continue;
    }
    if (!lp->rt_ready) {
      pkg_add_error(lp, "tool contributions need a working runtime");
      continue;
    }
    if (lp->ntools >= PKG_TOOLS_MAX) {
      pkg_add_error(lp, "too many package tools");
      break;
    }
    const char *handler = jstr(it, "handler");
    if (!handler || !handler[0])
      continue;
    if (cst_tool_find(name)) {
      char msg[200];
      snprintf(msg, sizeof(msg), "tool '%s' conflicts with an existing tool",
               name);
      pkg_add_error(lp, msg);
      continue;
    }
    snprintf(lp->tools[lp->ntools].name, sizeof(lp->tools[lp->ntools].name),
             "%s", name);
    snprintf(lp->tools[lp->ntools].handler,
             sizeof(lp->tools[lp->ntools].handler), "%s", handler);
    lp->ntools++;

    cst_tool_def_t def;
    memset(&def, 0, sizeof(def));
    def.name = name;
    const char *desc = jstr(it, "description");
    def.desc = desc ? desc : "";
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(it, "parameters");
    if (!schema)
      schema = cJSON_GetObjectItemCaseSensitive(it, "schema");
    char *schema_json = NULL;
    if (cJSON_IsObject(schema)) {
      schema_json = cJSON_PrintUnformatted(schema);
    } else {
      schema_json = strdup("{\"type\":\"object\",\"properties\":{}}");
    }
    def.schema_json = schema_json;
    const char *perm = jstr(it, "perm");
    if (perm && strcmp(perm, "read") == 0)
      def.perm = CST_TP_READ;
    else if (perm && strcmp(perm, "write") == 0)
      def.perm = CST_TP_WRITE;
    else if (perm && strcmp(perm, "net") == 0)
      def.perm = CST_TP_NET;
    else
      def.perm = CST_TP_SHELL;
    const char *pname = jstr(it, "perm_name");
    def.perm_name = pname;
    def.run_ex = pkg_tool_run;
    def.ud = lp;
    def.owner = lp->owner;
    if (cst_tool_register(&def) != 0) {
      char msg[200];
      snprintf(msg, sizeof(msg), "cannot register tool '%s'", name);
      pkg_add_error(lp, msg);
      lp->ntools--;
    }
    free(schema_json);
  }

  /* Skills */
  const cJSON *skills = cJSON_GetObjectItemCaseSensitive(contrib, "skills");
  if (cJSON_IsArray(skills)) {
    cJSON_ArrayForEach(it, skills) {
      if (!cJSON_IsString(it))
        continue;
      char sdir[OS_PATH_MAX];
      if (join_under(lp->dir, it->valuestring, sdir, sizeof(sdir), 0, err,
                     sizeof(err)) == 0) {
        char src[48];
        snprintf(src, sizeof(src), "package:%.36s", lp->id);
        /* Accept either a skills root (children carry SKILL.md) or a single
         * skill directory (SKILL.md directly inside); register the parent
         * as the root so the existing scanner discovers it. */
        char probe[OS_PATH_MAX + 16];
        os_stat_t sst;
        snprintf(probe, sizeof(probe), "%s/SKILL.md", sdir);
        if (os_stat(probe, &sst) == 0 && !sst.is_dir) {
          char parent[OS_PATH_MAX];
          snprintf(parent, sizeof(parent), "%s", sdir);
          char *slash = strrchr(parent, '/');
          char *bslash = strrchr(parent, '\\');
          if (bslash && (!slash || bslash > slash))
            slash = bslash;
          if (slash && slash != parent) {
            *slash = 0;
            cst_skills_add_root(parent, src);
          }
        } else {
          cst_skills_add_root(sdir, src);
        }
      }
    }
  } else {
    char sroot[OS_PATH_MAX];
    if (os_path_join(sroot, sizeof(sroot), lp->dir, "skills") == 0) {
      os_stat_t st;
      if (os_stat(sroot, &st) == 0 && st.is_dir) {
        char src[48];
        snprintf(src, sizeof(src), "package:%.36s", lp->id);
        cst_skills_add_root(sroot, src);
      }
    }
  }

  /* Prompts */
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "prompts")) {
    if (g_nprompts >= PKG_PROMPTS_MAX) {
      pkg_add_error(lp, "too many prompt blocks");
      break;
    }
    char *text = NULL;
    const char *inline_text = jstr(it, "text");
    const char *file = jstr(it, "file");
    if (inline_text)
      text = strdup(inline_text);
    else if (file && file[0]) {
      char e2[200] = "";
      text = read_text_under(lp->dir, file, 65536, e2, sizeof(e2));
      if (!text) {
        char msg[220];
        snprintf(msg, sizeof(msg), "prompt file: %.160s", e2);
        pkg_add_error(lp, msg);
      }
    }
    if (!text)
      continue;
    pkg_prompt_t *pb = &g_prompts[g_nprompts];
    memset(pb, 0, sizeof(*pb));
    const char *pid = jstr(it, "id");
    snprintf(pb->id, sizeof(pb->id), "%s",
             pid && pid[0] ? pid : "block");
    const char *mode = jstr(it, "mode");
    if (mode)
      snprintf(pb->mode, sizeof(pb->mode), "%s", mode);
    double ord = 100;
    (void)is_num(it, "order", &ord);
    pb->order = (int)ord;
    const char *pos = jstr(it, "position");
    pb->prepend = pos && strcmp(pos, "prepend") == 0;
    snprintf(pb->pkg_id, sizeof(pb->pkg_id), "%s", lp->id);
    pb->text = text;
    g_nprompts++;
  }

  /* Hooks */
  cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(contrib, "hooks")) {
    if (lp->nhooks >= PKG_HOOKS_MAX)
      break;
    const char *ev = jstr(it, "event");
    const char *handler = jstr(it, "handler");
    if (!ev || !handler)
      continue;
    pkg_hook_entry_t *h = &lp->hooks[lp->nhooks];
    snprintf(h->event, sizeof(h->event), "%s", ev);
    snprintf(h->handler, sizeof(h->handler), "%s", handler);
    double pr = 0;
    if (is_num(it, "priority", &pr))
      h->priority = (int)pr;
    lp->nhooks++;
  }

  /* Commands */
  cJSON_ArrayForEach(it,
                     cJSON_GetObjectItemCaseSensitive(contrib, "commands")) {
    if (lp->ncmds >= PKG_CMDS_MAX)
      break;
    const char *cn = jstr(it, "name");
    const char *handler = jstr(it, "handler");
    if (!cn || !handler)
      continue;
    pkg_cmd_entry_t *c = &lp->cmds[lp->ncmds];
    snprintf(c->name, sizeof(c->name), "%s", cn);
    const char *cd = jstr(it, "description");
    if (cd)
      snprintf(c->desc, sizeof(c->desc), "%s", cd);
    snprintf(c->handler, sizeof(c->handler), "%s", handler);
    lp->ncmds++;
  }

  g_nloaded++;
}

void cst_packages_unload(void) {
  pthread_mutex_lock(&g_hook_mu);
  for (int i = 0; i < g_nloaded; i++) {
    loaded_pkg_t *lp = &g_loaded[i];
    if (lp->id[0])
      cst_tool_unregister_owner(lp->owner);
    if (lp->rt_ready && lp->rt.rt)
      lp->rt.rt->destroy(&lp->rt);
    else if (lp->rt.rt)
      lp->rt.rt->destroy(&lp->rt);
    cJSON_Delete(lp->root);
  }
  memset(g_loaded, 0, sizeof(g_loaded));
  g_nloaded = 0;
  cst_modes_clear_source("package:");
  cst_skills_clear_roots("package:");
  for (int i = 0; i < g_nprompts; i++)
    free(g_prompts[i].text);
  memset(g_prompts, 0, sizeof(g_prompts));
  g_nprompts = 0;
  pthread_mutex_unlock(&g_hook_mu);
}

void cst_packages_load(const char *workspace, int trusted) {
  cst_packages_unload();
  snprintf(g_workspace, sizeof(g_workspace), "%s",
           workspace && workspace[0] ? workspace : ".");
  g_trusted = trusted;
  pkg_reg_t arr[CST_PKG_MAX];
  int n = reg_load(arr, CST_PKG_MAX);
  for (int i = 0; i < n; i++) {
    if (!arr[i].enabled)
      continue;
    load_one_package(arr[i].id, g_workspace);
  }
  if (g_nloaded > 0) {
    cst_skills_register_tool();
  }
}

void cst_pkg_reload(void) {
  char ws[OS_PATH_MAX];
  snprintf(ws, sizeof(ws), "%s", g_workspace[0] ? g_workspace : ".");
  cst_packages_unload();
  cst_packages_load(ws, g_trusted);
}

/* ── prompt blocks ──────────────────────────────────────────────────────── */

static int prompt_cmp(const void *a, const void *b) {
  const pkg_prompt_t *pa = *(const pkg_prompt_t *const *)a;
  const pkg_prompt_t *pb = *(const pkg_prompt_t *const *)b;
  if (pa->order != pb->order)
    return pa->order < pb->order ? -1 : 1;
  int c = strcmp(pa->pkg_id, pb->pkg_id);
  if (c)
    return c;
  return strcmp(pa->id, pb->id);
}

char *cst_pkg_prompt_blocks(const char *mode, int prepend) {
  const pkg_prompt_t *sel[PKG_PROMPTS_MAX];
  int n = 0;
  pthread_mutex_lock(&g_hook_mu);
  for (int i = 0; i < g_nprompts; i++) {
    pkg_prompt_t *p = &g_prompts[i];
    if (p->prepend != (prepend ? 1 : 0))
      continue;
    if (p->mode[0] && (!mode || strcmp(p->mode, mode) != 0))
      continue;
    sel[n++] = p;
  }
  qsort(sel, (size_t)n, sizeof(sel[0]), prompt_cmp);
  cst_buf_t b = {0};
  for (int i = 0; i < n; i++) {
    cst_buf_puts(&b, "\n");
    cst_buf_puts(&b, sel[i]->text);
    if (b.len && b.buf[b.len - 1] != '\n')
      cst_buf_puts(&b, "\n");
  }
  pthread_mutex_unlock(&g_hook_mu);
  return b.buf;
}

/* ── hook bus ───────────────────────────────────────────────────────────── */

static int pkg_has_hook(cst_plugin_hook_t h) {
  const char *name = cst_plugin_hook_name(h);
  for (int i = 0; i < g_nloaded; i++) {
    loaded_pkg_t *lp = &g_loaded[i];
    if (!lp->rt_ready || !lp->rt.rt || !lp->rt.rt->run_hook)
      continue;
    for (int j = 0; j < lp->nhooks; j++)
      if (strcmp(lp->hooks[j].event, name) == 0)
        return 1;
  }
  return 0;
}

int cst_pkg_hooks_armed(cst_plugin_hook_t h) {
  if (cst_plugin_hook_armed(h))
    return 1;
  pthread_mutex_lock(&g_hook_mu);
  int armed = pkg_has_hook(h);
  pthread_mutex_unlock(&g_hook_mu);
  return armed;
}

static char *pkg_hook_payload(loaded_pkg_t *lp, const char *event,
                              const cst_plugin_hook_in_t *in,
                              const cst_plugin_hook_out_t *out) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  cJSON_AddStringToObject(o, "hook", event);
  cJSON_AddStringToObject(o, "plugin", lp->id);
  cJSON_AddStringToObject(o, "package", lp->id);
  cJSON_AddStringToObject(o, "package_dir", lp->dir);
  if (in) {
    if (in->tool)
      cJSON_AddStringToObject(o, "tool", in->tool);
    if (in->text)
      cJSON_AddStringToObject(o, "text", in->text);
    const char *outp =
        out && out->output ? out->output : in->output;
    if (outp)
      cJSON_AddStringToObject(o, "output", outp);
    const char *argsp = out && out->args ? out->args : in->args;
    if (argsp) {
      cJSON *a = cJSON_Parse(argsp);
      if (cJSON_IsObject(a))
        cJSON_AddItemToObject(o, "args", a);
      else
        cJSON_Delete(a);
    }
    const char *hn = cst_plugin_hook_name((cst_plugin_hook_t)0);
    (void)hn;
    if (event && (strcmp(event, "after_tool") == 0 ||
                  strcmp(event, "turn_end") == 0))
      cJSON_AddNumberToObject(o, "exit_code", in->exit_code);
    if (event && strcmp(event, "turn_end") == 0)
      cJSON_AddNumberToObject(o, "rc", in->rc);
    if (event && strcmp(event, "after_answer") == 0) {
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

static int pkg_hook_apply(const char *json, cst_plugin_hook_out_t *out,
                          const cst_plugin_hook_in_t *in) {
  if (!json || !json[0])
    return 0;
  cJSON *root = cJSON_Parse(json);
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
  int deny_flag = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "deny"));
  if (deny_flag)
    out->deny = 1;
  if (cJSON_IsString(act)) {
    if (strcmp(act->valuestring, "deny") == 0)
      out->deny = 1;
    else if (strcmp(act->valuestring, "allow") != 0 &&
             strcmp(act->valuestring, "rewrite") != 0)
      bad = 1;
  }
  if (cJSON_IsObject(args)) {
    char *s = cJSON_PrintUnformatted(args);
    ctl_tool_call_t tmp;
    memset(&tmp, 0, sizeof(tmp));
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

typedef struct {
  loaded_pkg_t *lp;
  pkg_hook_entry_t *hk;
  int pkg_index;
  int hook_index;
} pkg_hook_run_t;

static int pkg_hook_run_cmp(const void *a, const void *b) {
  const pkg_hook_run_t *ha = a, *hb = b;
  if (ha->hk->priority != hb->hk->priority)
    return ha->hk->priority > hb->hk->priority ? -1 : 1;
  if (ha->pkg_index != hb->pkg_index)
    return ha->pkg_index < hb->pkg_index ? -1 : 1;
  return ha->hook_index < hb->hook_index ? -1 : 1;
}

int cst_pkg_hooks_run(cst_plugin_hook_t h, const cst_plugin_hook_in_t *in,
                      cst_plugin_hook_out_t *out) {
  int ran = cst_plugin_hook_run(h, in, out);
  if (!in || !out)
    return ran;
  const char *event = cst_plugin_hook_name(h);
  /* Fail open when another hook chain holds the lock. */
  if (pthread_mutex_trylock(&g_hook_mu) != 0)
    return ran;
  /* Gather matching hooks and run by descending priority; ties keep package
   * load order and declaration order (deterministic). */
  int cap = 0;
  for (int i = 0; i < g_nloaded; i++)
    cap += g_loaded[i].nhooks;
  pkg_hook_run_t *list = cap > 0 ? calloc((size_t)cap, sizeof(*list)) : NULL;
  int n = 0;
  if (list) {
    for (int i = 0; i < g_nloaded; i++) {
      loaded_pkg_t *lp = &g_loaded[i];
      if (!lp->rt_ready || !lp->rt.rt || !lp->rt.rt->run_hook)
        continue;
      for (int j = 0; j < lp->nhooks; j++) {
        pkg_hook_entry_t *hk = &lp->hooks[j];
        if (strcmp(hk->event, event) != 0)
          continue;
        list[n].lp = lp;
        list[n].hk = hk;
        list[n].pkg_index = i;
        list[n].hook_index = j;
        n++;
      }
    }
    if (n > 1)
      qsort(list, (size_t)n, sizeof(*list), pkg_hook_run_cmp);
  }
  for (int k = 0; k < n && !out->deny; k++) {
    loaded_pkg_t *lp = list[k].lp;
    pkg_hook_entry_t *hk = list[k].hk;
    char *payload = pkg_hook_payload(lp, event, in, out);
    if (!payload)
      continue;
    char err[240] = "";
    char *res = NULL;
    int rc = lp->rt.rt->run_hook(&lp->rt, hk->handler, event, payload, &res,
                                 err, sizeof(err));
    free(payload);
    ran++;
    if (rc != 0) {
      snprintf(lp->hook_error, sizeof(lp->hook_error), "%s: %.160s", event,
               err[0] ? err : "runtime error");
      free(res);
      continue;
    }
    if (res) {
      if (pkg_hook_apply(res, out, in) != 0)
        snprintf(lp->hook_error, sizeof(lp->hook_error), "%s: invalid answer",
                 event);
      else
        lp->hook_error[0] = 0;
      free(res);
    }
  }
  free(list);
  pthread_mutex_unlock(&g_hook_mu);
  return ran;
}

/* ── commands ───────────────────────────────────────────────────────────── */

int cst_pkg_command_count(void) {
  int n = 0;
  for (int i = 0; i < g_nloaded; i++)
    n += g_loaded[i].ncmds;
  return n;
}

int cst_pkg_command_at(int i, const char **package_id, const char **name,
                       const char **desc) {
  int k = 0;
  for (int p = 0; p < g_nloaded; p++) {
    loaded_pkg_t *lp = &g_loaded[p];
    for (int c = 0; c < lp->ncmds; c++) {
      if (k == i) {
        if (package_id)
          *package_id = lp->id;
        if (name)
          *name = lp->cmds[c].name;
        if (desc)
          *desc = lp->cmds[c].desc;
        return 1;
      }
      k++;
    }
  }
  return 0;
}

int cst_pkg_run_command(const char *pkg_id, const char *name, int argc,
                        char **argv, char **out, char *err, size_t err_sz) {
  *out = NULL;
  loaded_pkg_t *found = NULL;
  pkg_cmd_entry_t *cmd = NULL;
  for (int p = 0; p < g_nloaded && !found; p++) {
    loaded_pkg_t *lp = &g_loaded[p];
    if (pkg_id && pkg_id[0] && strcmp(lp->id, pkg_id) != 0)
      continue;
    for (int c = 0; c < lp->ncmds; c++) {
      if (strcmp(lp->cmds[c].name, name) == 0) {
        found = lp;
        cmd = &lp->cmds[c];
        break;
      }
    }
  }
  if (!found || !cmd) {
    perr(err, err_sz, "no such package command: %.64s", name ? name : "");
    return -1;
  }
  if (!found->rt_ready || !found->rt.rt) {
    perr(err, err_sz, "package runtime is not ready");
    return -1;
  }
  cJSON *o = cJSON_CreateObject();
  cJSON *a = cJSON_AddArrayToObject(o, "args");
  for (int i = 0; i < argc; i++)
    cJSON_AddItemToArray(a, cJSON_CreateString(argv[i] ? argv[i] : ""));
  cJSON_AddStringToObject(o, "package", found->id);
  cJSON_AddStringToObject(o, "command", cmd->name);
  char *json = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  if (!json) {
    perr(err, err_sz, "out of memory");
    return -1;
  }
  int rc = found->rt.rt->run_command(&found->rt, cmd->handler, json, out, err,
                                     err_sz);
  free(json);
  return rc;
}

/* ── inspect / build helper ─────────────────────────────────────────────── */

static void build_manifest_only_json(cJSON *o, cJSON *root) {
  add_manifest_summary(o, root, NULL);
}

/* ── staged uploads ─────────────────────────────────────────────────────── */

static int incoming_dir(char *out, size_t n, int create) {
  char dir[OS_PATH_MAX];
  if (packages_dir(dir, sizeof(dir), create) != 0)
    return -1;
  if (os_path_join(out, n, dir, ".incoming") != 0)
    return -1;
  if (create && os_mkdir_p(out, 0700) != 0)
    return -1;
  return 0;
}

int cst_pkg_stage_upload(const unsigned char *data, size_t len,
                         const char *name, char *sha_out, char *err,
                         size_t err_sz) {
  (void)name;
  cJSON *root = NULL;
  cst_zip_t z;
  char sha[65] = "";
  if (open_archive(data, len, &root, &z, sha, err, err_sz) != 0)
    return -1;
  cJSON_Delete(root);
  cst_forge_zip_close(&z);
  char dir[OS_PATH_MAX], path[OS_PATH_MAX];
  if (incoming_dir(dir, sizeof(dir), 1) != 0 ||
      os_path_join(path, sizeof(path), dir, sha) != 0) {
    perr(err, err_sz, "cannot stage upload");
    return -1;
  }
  char full[OS_PATH_MAX + 8];
  snprintf(full, sizeof(full), "%s.hmpk", path);
  if (write_file_atomic(full, data, len, err, err_sz) != 0)
    return -1;
  if (sha_out) {
    memcpy(sha_out, sha, 65);
  }
  return 0;
}

int cst_pkg_install_staged(const char *sha, int yes, char *err,
                           size_t err_sz) {
  if (!sha || strlen(sha) != 64) {
    perr(err, err_sz, "invalid staged token");
    return -1;
  }
  char dir[OS_PATH_MAX], base[OS_PATH_MAX], full[OS_PATH_MAX + 8];
  if (incoming_dir(dir, sizeof(dir), 0) != 0 ||
      os_path_join(base, sizeof(base), dir, sha) != 0) {
    perr(err, err_sz, "no staged upload");
    return -1;
  }
  snprintf(full, sizeof(full), "%s.hmpk", base);
  int rc = cst_pkg_install_file(full, sha, yes, err, err_sz);
  if (rc == 0)
    remove(full);
  return rc;
}

/* ── build .hmpk from a directory ───────────────────────────────────────── */

typedef struct {
  char **v;
  int n, cap;
} strlist_t;

static int strlist_add(strlist_t *l, const char *s) {
  if (l->n >= l->cap) {
    int nc = l->cap ? l->cap * 2 : 32;
    char **nv = realloc(l->v, (size_t)nc * sizeof(char *));
    if (!nv)
      return -1;
    l->v = nv;
    l->cap = nc;
  }
  l->v[l->n] = strdup(s);
  if (!l->v[l->n])
    return -1;
  l->n++;
  return 0;
}

static void strlist_free(strlist_t *l) {
  for (int i = 0; i < l->n; i++)
    free(l->v[i]);
  free(l->v);
  memset(l, 0, sizeof(*l));
}

static int collect_files(const char *root, const char *rel, strlist_t *out) {
  char dir[OS_PATH_MAX];
  if (rel[0])
    os_path_join(dir, sizeof(dir), root, rel);
  else
    snprintf(dir, sizeof(dir), "%s", root);
  os_dir_t *d = os_dir_open(dir);
  if (!d)
    return -1;
  const os_dirent_t *e;
  while ((e = os_dir_next(d)) != NULL) {
    if (e->is_link)
      continue; /* never package symlinks */
    char child[OS_PATH_MAX], crel[OS_PATH_MAX];
    if (os_path_join(child, sizeof(child), dir, e->name) != 0)
      continue;
    if (rel[0])
      snprintf(crel, sizeof(crel), "%s/%s", rel, e->name);
    else
      snprintf(crel, sizeof(crel), "%s", e->name);
    if (e->is_dir) {
      if (collect_files(root, crel, out) != 0) {
        os_dir_close(d);
        return -1;
      }
    } else {
      if (strlist_add(out, crel) != 0) {
        os_dir_close(d);
        return -1;
      }
    }
  }
  os_dir_close(d);
  return 0;
}

static int cmp_str(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int cst_pkg_build_dir(const char *dir, const char *out_path, char *err,
                      size_t err_sz) {
  if (!dir || !out_path) {
    perr(err, err_sz, "usage: build <dir> -o <out.hmpk>");
    return -1;
  }
  os_stat_t st;
  if (os_stat(dir, &st) != 0 || !st.is_dir) {
    perr(err, err_sz, "not a directory: %.200s", dir);
    return -1;
  }
  char mpath[OS_PATH_MAX];
  if (os_path_join(mpath, sizeof(mpath), dir, "hmpk.json") != 0) {
    perr(err, err_sz, "path too long");
    return -1;
  }
  unsigned char *mbuf = NULL;
  size_t mlen = 0;
  if (read_file_bytes(mpath, &mbuf, &mlen, PKG_MAX_MANIFEST, err, err_sz) !=
      0)
    return -1;
  cJSON *root = cJSON_Parse((char *)mbuf);
  free(mbuf);
  if (!root) {
    perr(err, err_sz, "hmpk.json is not valid JSON");
    return -1;
  }
  if (validate_manifest(root, err, err_sz) != 0) {
    cJSON_Delete(root);
    return -1;
  }
  cJSON_Delete(root);

  strlist_t files = {0};
  if (collect_files(dir, "", &files) != 0) {
    strlist_free(&files);
    perr(err, err_sz, "cannot walk %.160s", dir);
    return -1;
  }
  qsort(files.v, (size_t)files.n, sizeof(files.v[0]), cmp_str);
  cst_zip_new_ent_t *ents =
      calloc((size_t)(files.n > 0 ? files.n : 1), sizeof(*ents));
  unsigned char **bufs =
      calloc((size_t)(files.n > 0 ? files.n : 1), sizeof(*bufs));
  if (!ents || !bufs) {
    free(ents);
    free(bufs);
    strlist_free(&files);
    perr(err, err_sz, "out of memory");
    return -1;
  }
  int ok = 1;
  for (int i = 0; i < files.n; i++) {
    char full[OS_PATH_MAX];
    os_path_join(full, sizeof(full), dir, files.v[i]);
    size_t flen = 0;
    if (read_file_bytes(full, &bufs[i], &flen, PKG_MAX_FILE_BYTES, err,
                        err_sz) != 0) {
      ok = 0;
      break;
    }
    ents[i].name = files.v[i];
    ents[i].data = bufs[i];
    ents[i].len = flen;
    ents[i].deflate = 1;
  }
  cst_fbuf_t out;
  cst_fbuf_init(&out);
  int rc = ok ? cst_forge_zip_write(&out, ents, files.n, err, err_sz) : -1;
  for (int i = 0; i < files.n; i++)
    free(bufs[i]);
  free(bufs);
  free(ents);
  strlist_free(&files);
  if (rc != 0) {
    cst_fbuf_free(&out);
    return -1;
  }
  rc = write_file_atomic(out_path, out.p, out.len, err, err_sz);
  cst_fbuf_free(&out);
  return rc;
}

/* Keep a referenced helper exported for future manifest-only diagnostics. */
void cst_pkg_manifest_summary_json(cJSON *o, cJSON *root) {
  build_manifest_only_json(o, root);
}
