/* Hermit 1.5 extension runtime adapter: embedded Lua 5.4.7 sandbox.
 *
 * One lua_State per enabled package. Only the safe standard libraries are
 * opened; os/io/package/debug and dofile/loadfile/load/require are removed.
 * Binary chunks are rejected (luaL_loadbufferx mode "t"). A custom allocator
 * enforces memory_mb, and an instruction-count hook + wall-clock deadline
 * enforce instruction_budget and timeout_ms. Host capabilities are exposed
 * under the `hermit` table and are permission-checked in packages.c.
 */
#define _POSIX_C_SOURCE 200809L

#include "cst_ext_runtime.h"

#include "cJSON.h"
#include "os_compat.h"

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LUA_HOOK_EVERY 10000
#define LUA_DEFAULT_BUDGET 20000000L
#define LUA_DEFAULT_TIMEOUT_MS 5000

typedef struct lua_inst {
  lua_State *L;
  cst_ext_pkg_t *pkg;
  size_t mem_used;
  size_t mem_limit;
  long steps_left;
  long budget;
  double deadline;
  int timeout_ms;
  int tripped; /* 0 none, 1 instruction budget, 2 wall-clock timeout */
  pthread_mutex_t mu;
} lua_inst_t;

static const char *CHUNKS_KEY = "hermit.chunks";

/* ── runtime adapter registry ───────────────────────────────────────────── */

static cst_ext_runtime_t g_rt[8];
static int g_nrt;
static pthread_mutex_t g_rt_mu = PTHREAD_MUTEX_INITIALIZER;

int cst_ext_runtime_register(const cst_ext_runtime_t *rt) {
  if (!rt || !rt->name || !rt->name[0] || !rt->init || !rt->destroy ||
      !rt->invoke_tool || !rt->run_hook || !rt->run_command ||
      rt->api_version != 1)
    return -1;
  pthread_mutex_lock(&g_rt_mu);
  for (int i = 0; i < g_nrt; i++) {
    if (strcmp(g_rt[i].name, rt->name) == 0) {
      pthread_mutex_unlock(&g_rt_mu);
      return -1;
    }
  }
  if (g_nrt >= (int)(sizeof(g_rt) / sizeof(g_rt[0]))) {
    pthread_mutex_unlock(&g_rt_mu);
    return -1;
  }
  g_rt[g_nrt++] = *rt;
  pthread_mutex_unlock(&g_rt_mu);
  return 0;
}

const cst_ext_runtime_t *cst_ext_runtime_find(const char *name) {
  if (!name || !name[0])
    return NULL;
  pthread_mutex_lock(&g_rt_mu);
  const cst_ext_runtime_t *hit = NULL;
  for (int i = 0; i < g_nrt; i++) {
    if (strcmp(g_rt[i].name, name) == 0) {
      hit = &g_rt[i];
      break;
    }
  }
  pthread_mutex_unlock(&g_rt_mu);
  return hit;
}

int cst_ext_runtime_count(void) {
  pthread_mutex_lock(&g_rt_mu);
  int n = g_nrt;
  pthread_mutex_unlock(&g_rt_mu);
  return n;
}

const cst_ext_runtime_t *cst_ext_runtime_at(int i) {
  pthread_mutex_lock(&g_rt_mu);
  const cst_ext_runtime_t *r = (i >= 0 && i < g_nrt) ? &g_rt[i] : NULL;
  pthread_mutex_unlock(&g_rt_mu);
  return r;
}

/* ── JSON <-> Lua ──────────────────────────────────────────────────────── */

static void json_to_lua(lua_State *L, const cJSON *j, int depth) {
  if (!j || depth > 32) {
    lua_pushnil(L);
    return;
  }
  if (cJSON_IsNull(j)) {
    lua_pushnil(L);
  } else if (cJSON_IsBool(j)) {
    lua_pushboolean(L, cJSON_IsTrue(j));
  } else if (cJSON_IsNumber(j)) {
    double d = j->valuedouble;
    if (d >= -4.0e15 && d <= 4.0e15 && d == floor(d))
      lua_pushinteger(L, (lua_Integer)(long long)d);
    else
      lua_pushnumber(L, (lua_Number)d);
  } else if (cJSON_IsString(j)) {
    const char *s = j->valuestring ? j->valuestring : "";
    lua_pushlstring(L, s, strlen(s));
  } else if (cJSON_IsArray(j)) {
    lua_createtable(L, 0, 0);
    int idx = 1;
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, j) {
      json_to_lua(L, it, depth + 1);
      lua_rawseti(L, -2, idx++);
    }
  } else if (cJSON_IsObject(j)) {
    lua_createtable(L, 0, 0);
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, j) {
      if (!it->string)
        continue;
      json_to_lua(L, it, depth + 1);
      lua_setfield(L, -2, it->string);
    }
  } else {
    lua_pushnil(L);
  }
}

static int push_json_text(lua_State *L, const char *json) {
  if (!json || !json[0]) {
    lua_pushnil(L);
    return 0;
  }
  cJSON *j = cJSON_Parse(json);
  if (!j) {
    lua_pushnil(L);
    return 0;
  }
  json_to_lua(L, j, 0);
  cJSON_Delete(j);
  return 1;
}

static cJSON *lua_to_json(lua_State *L, int idx, int depth);

static int table_is_array(lua_State *L, int idx, lua_Integer len) {
  if (len <= 0)
    return 0;
  int is_arr = 1;
  lua_pushnil(L);
  while (lua_next(L, idx) != 0) {
    if (lua_type(L, -2) != LUA_TNUMBER || !lua_isinteger(L, -2)) {
      is_arr = 0;
      lua_pop(L, 2);
      break;
    }
    lua_Integer k = lua_tointeger(L, -2);
    if (k < 1 || k > len) {
      is_arr = 0;
      lua_pop(L, 2);
      break;
    }
    lua_pop(L, 1);
  }
  return is_arr;
}

static cJSON *lua_to_json(lua_State *L, int idx, int depth) {
  idx = lua_absindex(L, idx);
  if (depth > 24)
    return cJSON_CreateNull();
  switch (lua_type(L, idx)) {
  case LUA_TNIL:
  case LUA_TNONE:
    return cJSON_CreateNull();
  case LUA_TBOOLEAN:
    return cJSON_CreateBool(lua_toboolean(L, idx));
  case LUA_TNUMBER: {
    if (lua_isinteger(L, idx))
      return cJSON_CreateNumber((double)lua_tointeger(L, idx));
    double d = (double)lua_tonumber(L, idx);
    if (isnan(d) || isinf(d))
      return cJSON_CreateNull();
    return cJSON_CreateNumber(d);
  }
  case LUA_TSTRING: {
    size_t n = 0;
    const char *s = lua_tolstring(L, idx, &n);
    if (strlen(s) == n)
      return cJSON_CreateString(s);
    /* embedded NUL: still keep the prefix before it */
    char *tmp = malloc(n + 1);
    if (!tmp)
      return cJSON_CreateNull();
    memcpy(tmp, s, n);
    tmp[n] = 0;
    cJSON *j = cJSON_CreateString(tmp);
    free(tmp);
    return j;
  }
  case LUA_TTABLE: {
    lua_Integer len = (lua_Integer)lua_rawlen(L, idx);
    if (table_is_array(L, idx, len)) {
      cJSON *arr = cJSON_CreateArray();
      for (lua_Integer i = 1; i <= len; i++) {
        lua_rawgeti(L, idx, i);
        cJSON_AddItemToArray(arr, lua_to_json(L, -1, depth + 1));
        lua_pop(L, 1);
      }
      return arr;
    }
    cJSON *obj = cJSON_CreateObject();
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
      char kbuf[64];
      const char *key = NULL;
      int kt = lua_type(L, -2);
      if (kt == LUA_TSTRING) {
        key = lua_tostring(L, -2);
      } else if (kt == LUA_TNUMBER) {
        snprintf(kbuf, sizeof(kbuf), "%lld",
                 (long long)lua_tointeger(L, -2));
        key = kbuf;
      }
      if (!key) {
        lua_pop(L, 1);
        continue;
      }
      cJSON *val = lua_to_json(L, -1, depth + 1);
      cJSON_AddItemToObject(obj, key, val);
      lua_pop(L, 1);
    }
    return obj;
  }
  default:
    return cJSON_CreateNull();
  }
}

static char *lua_value_json(lua_State *L, int idx) {
  cJSON *j = lua_to_json(L, idx, 0);
  char *s = j ? cJSON_PrintUnformatted(j) : NULL;
  cJSON_Delete(j);
  return s;
}

/* ── sandbox ───────────────────────────────────────────────────────────── */

static void *l_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
  lua_inst_t *in = ud;
  size_t old = ptr ? osize : 0;
  if (nsize == 0) {
    free(ptr);
    if (in->mem_used >= old)
      in->mem_used -= old;
    else
      in->mem_used = 0;
    return NULL;
  }
  if (nsize > old) {
    size_t grow = nsize - old;
    if (in->mem_used + grow > in->mem_limit)
      return NULL;
  }
  void *np = realloc(ptr, nsize);
  if (!np)
    return NULL;
  if (nsize >= old)
    in->mem_used += nsize - old;
  else
    in->mem_used -= old - nsize;
  return np;
}

static void l_hook(lua_State *L, lua_Debug *ar) {
  (void)ar;
  void *ud = NULL;
  lua_getallocf(L, &ud);
  lua_inst_t *in = ud;
  if (!in)
    return;
  if (in->steps_left > 0)
    in->steps_left--;
  if (in->steps_left <= 0) {
    in->tripped = 1;
    luaL_error(L, "script exceeded its instruction budget");
  }
  if (in->deadline > 0 && os_now_ms() > in->deadline) {
    in->tripped = 2;
    luaL_error(L, "script timed out");
  }
}

static void arm(lua_inst_t *in) {
  long steps = in->budget > 0
                   ? (in->budget + LUA_HOOK_EVERY - 1) / LUA_HOOK_EVERY
                   : 1;
  if (steps < 1)
    steps = 1;
  in->steps_left = steps;
  in->timeout_ms = in->timeout_ms > 0 ? in->timeout_ms : LUA_DEFAULT_TIMEOUT_MS;
  in->deadline = os_now_ms() + (double)in->timeout_ms;
  in->tripped = 0;
}

static int safe_rel(const char *rel) {
  if (!rel || !rel[0] || rel[0] == '/' || rel[0] == '\\')
    return 0;
  if (strlen(rel) > 800)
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
    if (n == 0 || (n == 2 && p[0] == '.' && p[1] == '.'))
      return 0;
    if (!q)
      break;
    p = q + 1;
  }
  return 1;
}

/* ── host API (`hermit.*`) ─────────────────────────────────────────────── */

static lua_inst_t *up_inst(lua_State *L) {
  lua_inst_t *in = lua_touserdata(L, lua_upvalueindex(1));
  return in;
}

static cst_ext_pkg_t *up_pkg(lua_State *L) {
  lua_inst_t *in = up_inst(L);
  return in ? in->pkg : NULL;
}

static int l_info(lua_State *L) {
  lua_inst_t *in = up_inst(L);
  cst_ext_pkg_t *p = in->pkg;
  lua_createtable(L, 0, 6);
  lua_pushstring(L, p->id);
  lua_setfield(L, -2, "id");
  lua_pushstring(L, p->version);
  lua_setfield(L, -2, "version");
  lua_pushinteger(L, 1);
  lua_setfield(L, -2, "api");
  lua_pushstring(L, "lua");
  lua_setfield(L, -2, "engine");
  lua_pushstring(L, p->dir);
  lua_setfield(L, -2, "dir");
  lua_pushstring(L, p->host && p->host->workspace ? p->host->workspace : "");
  lua_setfield(L, -2, "workspace");
  return 1;
}

static int l_log(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *msg = luaL_optstring(L, 1, "");
  if (p->host && p->host->log)
    p->host->log(p->host->ud, msg);
  return 0;
}

static int l_perm(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *name = luaL_checkstring(L, 1);
  int ok = p->host && p->host->has_perm && p->host->has_perm(p->host->ud, name);
  lua_pushboolean(L, ok);
  return 1;
}

static int push_host_json_or_err(lua_State *L, int rc, char *json, char *err) {
  if (rc != 0) {
    char msg[256];
    snprintf(msg, sizeof(msg), "%s", err[0] ? err : "host call failed");
    free(json);
    return luaL_error(L, "%s", msg);
  }
  if (!json) {
    lua_pushnil(L);
    return 1;
  }
  if (!push_json_text(L, json)) {
    free(json);
    return luaL_error(L, "host returned invalid JSON");
  }
  free(json);
  return 1;
}

static int l_fs_read(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *rel = luaL_checkstring(L, 1);
  char err[240] = "";
  char *buf = NULL;
  size_t len = 0;
  int rc = p->host && p->host->fs_read
               ? p->host->fs_read(p->host->ud, rel, &buf, &len, err,
                                  sizeof(err))
               : -1;
  if (rc != 0) {
    free(buf);
    return luaL_error(L, "%s", err[0] ? err : "fs.read failed");
  }
  lua_pushlstring(L, buf ? buf : "", len);
  free(buf);
  return 1;
}

static int l_fs_write(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *rel = luaL_checkstring(L, 1);
  size_t len = 0;
  const char *data = luaL_checklstring(L, 2, &len);
  char err[240] = "";
  int rc = p->host && p->host->fs_write
               ? p->host->fs_write(p->host->ud, rel, data, len, err,
                                   sizeof(err))
               : -1;
  if (rc != 0)
    return luaL_error(L, "%s", err[0] ? err : "fs.write failed");
  lua_pushboolean(L, 1);
  return 1;
}

static int l_fs_list(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *rel = luaL_optstring(L, 1, "");
  char err[240] = "";
  char *json = NULL;
  int rc = p->host && p->host->fs_list
               ? p->host->fs_list(p->host->ud, rel, &json, err, sizeof(err))
               : -1;
  if (rc != 0) {
    char msg[256];
    snprintf(msg, sizeof(msg), "%s", err[0] ? err : "fs.list failed");
    free(json);
    return luaL_error(L, "%s", msg);
  }
  if (!json) {
    lua_createtable(L, 0, 0);
    return 1;
  }
  if (!push_json_text(L, json)) {
    free(json);
    return luaL_error(L, "fs.list returned invalid JSON");
  }
  free(json);
  return 1;
}

static int l_settings_get(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *key = luaL_checkstring(L, 1);
  char err[240] = "";
  char *json = NULL;
  int rc = p->host && p->host->settings_get
               ? p->host->settings_get(p->host->ud, key, &json, err,
                                       sizeof(err))
               : -1;
  if (rc == 0 && json && json[0]) {
    if (push_json_text(L, json)) {
      free(json);
      return 1;
    }
  }
  free(json);
  if (rc != 0 && err[0])
    return luaL_error(L, "%s", err);
  if (lua_gettop(L) >= 2) {
    lua_pushvalue(L, 2);
    return 1;
  }
  lua_pushnil(L);
  return 1;
}

static int l_settings_set(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *key = luaL_checkstring(L, 1);
  cJSON *v = lua_to_json(L, 2, 0);
  char *json = v ? cJSON_PrintUnformatted(v) : NULL;
  cJSON_Delete(v);
  if (!json)
    json = strdup("null");
  char err[240] = "";
  int rc = p->host && p->host->settings_set
               ? p->host->settings_set(p->host->ud, key, json, err,
                                       sizeof(err))
               : -1;
  free(json);
  if (rc != 0)
    return luaL_error(L, "%s", err[0] ? err : "settings.set failed");
  return 0;
}

static int l_tools_list(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  char err[240] = "";
  char *json = NULL;
  int rc = p->host && p->host->tools_list
               ? p->host->tools_list(p->host->ud, &json, err, sizeof(err))
               : -1;
  return push_host_json_or_err(L, rc, json, err);
}

static int l_tools_call(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *tool = luaL_checkstring(L, 1);
  char *args = NULL;
  if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
    if (lua_istable(L, 2))
      args = lua_value_json(L, 2);
    else
      args = strdup(luaL_checkstring(L, 2));
  }
  if (!args)
    args = strdup("{}");
  char err[240] = "";
  char *out = NULL;
  int exit_code = 0;
  int rc = p->host && p->host->tools_call
               ? p->host->tools_call(p->host->ud, tool, args, &out,
                                     &exit_code, err, sizeof(err))
               : -1;
  free(args);
  if (rc != 0) {
    char msg[256];
    snprintf(msg, sizeof(msg), "%s",
             err[0] ? err : "tools.call failed");
    free(out);
    return luaL_error(L, "%s", msg);
  }
  lua_pushstring(L, out ? out : "");
  lua_pushinteger(L, exit_code);
  free(out);
  return 2;
}

static int l_modes_list(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  char err[240] = "";
  char *json = NULL;
  int rc = p->host && p->host->modes_list
               ? p->host->modes_list(p->host->ud, &json, err, sizeof(err))
               : -1;
  return push_host_json_or_err(L, rc, json, err);
}

static int l_modes_get(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *id = luaL_checkstring(L, 1);
  char err[240] = "";
  char *json = NULL;
  int rc = p->host && p->host->modes_get
               ? p->host->modes_get(p->host->ud, id, &json, err, sizeof(err))
               : -1;
  return push_host_json_or_err(L, rc, json, err);
}

static int l_net_get(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *url = luaL_checkstring(L, 1);
  char err[240] = "";
  char *out = NULL;
  long status = 0;
  int rc = p->host && p->host->net_request
               ? p->host->net_request(p->host->ud, "GET", url, NULL, &out,
                                      &status, err, sizeof(err))
               : -1;
  if (rc != 0) {
    char msg[256];
    snprintf(msg, sizeof(msg), "%s", err[0] ? err : "net.get failed");
    free(out);
    return luaL_error(L, "%s", msg);
  }
  lua_pushstring(L, out ? out : "");
  lua_pushinteger(L, (lua_Integer)status);
  free(out);
  return 2;
}

static int l_net_post(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *url = luaL_checkstring(L, 1);
  const char *body = luaL_optstring(L, 2, "");
  char err[240] = "";
  char *out = NULL;
  long status = 0;
  int rc = p->host && p->host->net_request
               ? p->host->net_request(p->host->ud, "POST", url, body, &out,
                                      &status, err, sizeof(err))
               : -1;
  if (rc != 0) {
    char msg[256];
    snprintf(msg, sizeof(msg), "%s", err[0] ? err : "net.post failed");
    free(out);
    return luaL_error(L, "%s", msg);
  }
  lua_pushstring(L, out ? out : "");
  lua_pushinteger(L, (lua_Integer)status);
  free(out);
  return 2;
}

static int l_proc_exec(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  const char *cmd = luaL_checkstring(L, 1);
  char err[240] = "";
  char *out = NULL;
  int exit_code = 0;
  int rc = p->host && p->host->shell_exec
               ? p->host->shell_exec(p->host->ud, cmd, &out, &exit_code, err,
                                     sizeof(err))
               : -1;
  if (rc != 0) {
    char msg[256];
    snprintf(msg, sizeof(msg), "%s", err[0] ? err : "proc.exec failed");
    free(out);
    return luaL_error(L, "%s", msg);
  }
  lua_pushstring(L, out ? out : "");
  lua_pushinteger(L, exit_code);
  free(out);
  return 2;
}

static int l_session_info(lua_State *L) {
  cst_ext_pkg_t *p = up_pkg(L);
  char err[240] = "";
  char *json = NULL;
  int rc = p->host && p->host->session_info
               ? p->host->session_info(p->host->ud, &json, err, sizeof(err))
               : -1;
  return push_host_json_or_err(L, rc, json, err);
}

static void set_cfunc(lua_State *L, const char *name, lua_CFunction fn,
                      lua_inst_t *in) {
  lua_pushlightuserdata(L, in);
  lua_pushcclosure(L, fn, 1);
  lua_setfield(L, -2, name);
}

static void install_hermit(lua_State *L, lua_inst_t *in) {
  lua_newtable(L);
  set_cfunc(L, "info", l_info, in);
  set_cfunc(L, "log", l_log, in);
  set_cfunc(L, "perm", l_perm, in);

  lua_newtable(L);
  set_cfunc(L, "read", l_fs_read, in);
  set_cfunc(L, "write", l_fs_write, in);
  set_cfunc(L, "list", l_fs_list, in);
  lua_setfield(L, -2, "fs");

  lua_newtable(L);
  set_cfunc(L, "get", l_settings_get, in);
  set_cfunc(L, "set", l_settings_set, in);
  lua_setfield(L, -2, "settings");

  lua_newtable(L);
  set_cfunc(L, "list", l_tools_list, in);
  set_cfunc(L, "call", l_tools_call, in);
  lua_setfield(L, -2, "tools");

  lua_newtable(L);
  set_cfunc(L, "list", l_modes_list, in);
  set_cfunc(L, "get", l_modes_get, in);
  lua_setfield(L, -2, "modes");

  lua_newtable(L);
  set_cfunc(L, "get", l_net_get, in);
  set_cfunc(L, "post", l_net_post, in);
  lua_setfield(L, -2, "net");

  lua_newtable(L);
  set_cfunc(L, "exec", l_proc_exec, in);
  lua_setfield(L, -2, "proc");

  lua_newtable(L);
  set_cfunc(L, "info", l_session_info, in);
  lua_setfield(L, -2, "session");

  lua_setglobal(L, "hermit");
}

static void open_safe_libs(lua_State *L) {
  static const struct {
    const char *name;
    lua_CFunction openf;
  } libs[] = {
      {"_G", luaopen_base},
      {LUA_STRLIBNAME, luaopen_string},
      {LUA_TABLIBNAME, luaopen_table},
      {LUA_MATHLIBNAME, luaopen_math},
      {LUA_UTF8LIBNAME, luaopen_utf8},
      {LUA_COLIBNAME, luaopen_coroutine},
  };
  for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
    luaL_requiref(L, libs[i].name, libs[i].openf, 1);
    lua_pop(L, 1);
  }
  /* Drop escapes: no files, no modules, no bytecode loader, no subprocess. */
  static const char *const DROP[] = {
      "dofile", "loadfile", "load", "require", "collectgarbage",
      "print", "warn", "package", "os", "io", "debug"};
  for (size_t i = 0; i < sizeof(DROP) / sizeof(DROP[0]); i++) {
    lua_pushnil(L);
    lua_setglobal(L, DROP[i]);
  }
  lua_getglobal(L, LUA_STRLIBNAME);
  if (lua_istable(L, -1)) {
    lua_pushnil(L);
    lua_setfield(L, -2, "dump");
  }
  lua_pop(L, 1);
}

/* ── handler resolution and execution ──────────────────────────────────── */

static int read_small_file(const char *path, char **out, size_t *len,
                           size_t max_len, char *err, size_t err_sz) {
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    snprintf(err, err_sz, "cannot open %.200s", path);
    return -1;
  }
  fseek(fp, 0, SEEK_END);
  long sz = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (sz < 0 || (size_t)sz > max_len) {
    fclose(fp);
    snprintf(err, err_sz, "file too large: %.200s", path);
    return -1;
  }
  char *buf = malloc((size_t)sz + 1);
  if (!buf) {
    fclose(fp);
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  size_t got = fread(buf, 1, (size_t)sz, fp);
  fclose(fp);
  buf[got] = 0;
  *out = buf;
  *len = got;
  return 0;
}

/* Push registry chunks table on the stack. */
static void push_chunks(lua_State *L) {
  lua_pushstring(L, CHUNKS_KEY);
  lua_rawget(L, LUA_REGISTRYINDEX);
  if (!lua_istable(L, -1)) {
    lua_pop(L, 1);
    lua_newtable(L);
    lua_pushstring(L, CHUNKS_KEY);
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
  }
}

/* Look up `name` (dotted) from the table/root at rootidx. Pushes the found
 * value (or nil); returns 1 when it is a function. */
static int lookup_in_root(lua_State *L, int rootidx, const char *name) {
  int ab = lua_absindex(L, rootidx);
  lua_pushvalue(L, ab);
  const char *p = name;
  for (;;) {
    const char *dot = strchr(p, '.');
    size_t n = dot ? (size_t)(dot - p) : strlen(p);
    if (n == 0 || n >= 120) {
      lua_pop(L, 1);
      lua_pushnil(L);
      return 0;
    }
    if (!lua_istable(L, -1)) {
      lua_pop(L, 1);
      lua_pushnil(L);
      return 0;
    }
    char seg[128];
    memcpy(seg, p, n);
    seg[n] = 0;
    lua_getfield(L, -1, seg);
    lua_remove(L, -2);
    if (!dot)
      break;
    p = dot + 1;
  }
  return lua_type(L, -1) == LUA_TFUNCTION;
}

static int ensure_loaded(lua_inst_t *in, const char *rel, char *err,
                         size_t err_sz) {
  lua_State *L = in->L;
  if (!safe_rel(rel)) {
    snprintf(err, err_sz, "unsafe script path: %.120s", rel ? rel : "");
    return -1;
  }
  push_chunks(L);
  lua_getfield(L, -1, rel);
  if (!lua_isnil(L, -1)) {
    lua_pop(L, 2);
    return 0;
  }
  lua_pop(L, 1); /* nil */
  char path[CST_EXT_DIR_MAX + 300];
  snprintf(path, sizeof(path), "%s/%s", in->pkg->dir, rel);
  char *src = NULL;
  size_t len = 0;
  if (read_small_file(path, &src, &len, 4u * 1024u * 1024u, err, err_sz) !=
      0) {
    lua_pop(L, 1); /* chunks table */
    return -1;
  }
  char chunkname[512];
  snprintf(chunkname, sizeof(chunkname), "@%.450s", rel);
  int rc = luaL_loadbufferx(L, src, len, chunkname, "t");
  free(src);
  if (rc != LUA_OK) {
    const char *msg = lua_tostring(L, -1);
    snprintf(err, err_sz, "%.200s", msg ? msg : "lua load error");
    lua_pop(L, 2); /* error + chunks table */
    return -1;
  }
  rc = lua_pcall(L, 0, 1, 0);
  if (rc != LUA_OK) {
    const char *msg = lua_tostring(L, -1);
    if (in->tripped == 1)
      snprintf(err, err_sz, "script exceeded its instruction budget");
    else if (in->tripped == 2)
      snprintf(err, err_sz, "script timed out after %d ms", in->timeout_ms);
    else
      snprintf(err, err_sz, "%.200s", msg ? msg : "lua error");
    lua_pop(L, 2); /* error + chunks table */
    return -1;
  }
  /* chunks table is at -2, result at -1 */
  if (lua_isnil(L, -1)) {
    lua_pop(L, 1);
    lua_pushboolean(L, 1);
  }
  lua_setfield(L, -2, rel);
  lua_pop(L, 1); /* chunks */
  return 0;
}

static int push_handler(lua_inst_t *in, const char *handler, char *err,
                        size_t err_sz) {
  lua_State *L = in->L;
  if (!handler || !handler[0]) {
    snprintf(err, err_sz, "missing handler");
    return -1;
  }
  char file[256] = "";
  const char *func = NULL;
  const char *colon = strchr(handler, ':');
  if (colon) {
    size_t n = (size_t)(colon - handler);
    if (n == 0 || n >= sizeof(file)) {
      snprintf(err, err_sz, "bad handler: %.120s", handler);
      return -1;
    }
    memcpy(file, handler, n);
    file[n] = 0;
    func = colon + 1;
  } else {
    if (!in->pkg->entry[0]) {
      snprintf(err, err_sz,
               "handler needs file:func (no runtime.entry): %.120s", handler);
      return -1;
    }
    snprintf(file, sizeof(file), "%s", in->pkg->entry);
    func = handler;
  }
  if (!func || !func[0]) {
    snprintf(err, err_sz, "missing function in handler");
    return -1;
  }
  if (ensure_loaded(in, file, err, err_sz) != 0)
    return -1;
  /* Chunk result table (if any) is cached in chunks[file]. */
  push_chunks(L);
  lua_getfield(L, -1, file); /* chunks, cached */
  int got = 0;
  if (lua_istable(L, -1)) {
    if (lookup_in_root(L, -1, func)) {
      /* stack: chunks, cached_table, func -> drop cached table */
      lua_remove(L, -2);
      lua_remove(L, -2); /* drop chunks */
      got = 1;
    } else {
      lua_pop(L, 1); /* nil */
    }
  }
  if (!got)
    lua_pop(L, 1); /* cached value */
  lua_pop(L, 1);   /* chunks */
  if (got)
    return 0;
  /* Fall back to a global function. */
  lua_pushglobaltable(L);
  if (lookup_in_root(L, -1, func)) {
    lua_remove(L, -2); /* drop globals */
    return 0;
  }
  lua_pop(L, 2); /* nil + globals */
  snprintf(err, err_sz, "handler not found: %.120s:%.80s", file, func);
  return -1;
}

typedef enum {
  CALL_TOOL = 0,
  CALL_HOOK,
  CALL_COMMAND,
  CALL_PROMPT
} call_kind_t;

static void set_call_error(lua_inst_t *in, const char *msg, char *err,
                           size_t err_sz) {
  if (in->tripped == 1)
    snprintf(err, err_sz, "script exceeded its instruction budget");
  else if (in->tripped == 2)
    snprintf(err, err_sz, "script timed out after %d ms", in->timeout_ms);
  else
    snprintf(err, err_sz, "%.200s", msg ? msg : "lua error");
}

static int extract_tool_result(lua_State *L, char **out, int *exit_code) {
  int t = lua_type(L, -1);
  if (t == LUA_TNIL || t == LUA_TNONE) {
    *out = strdup("");
    if (exit_code)
      *exit_code = 0;
    return 0;
  }
  if (exit_code)
    *exit_code = 0;
  if (t == LUA_TTABLE) {
    lua_getfield(L, -1, "error");
    if (lua_isstring(L, -1)) {
      const char *e = lua_tostring(L, -1);
      char *s = malloc(strlen(e) + 8);
      if (s)
        sprintf(s, "error: %s", e);
      *out = s ? s : strdup("error");
      if (exit_code)
        *exit_code = 1;
      lua_pop(L, 1);
      return 0;
    }
    lua_pop(L, 1);
    lua_getfield(L, -1, "exit_code");
    if (exit_code && lua_isnumber(L, -1))
      *exit_code = (int)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, -1, "output");
    if (lua_isstring(L, -1)) {
      *out = strdup(lua_tostring(L, -1));
      lua_pop(L, 1);
      return 0;
    }
    lua_pop(L, 1);
  }
  if (t == LUA_TSTRING) {
    *out = strdup(lua_tostring(L, -1));
    return 0;
  }
  char *j = lua_value_json(L, -1);
  *out = j ? j : strdup("");
  return 0;
}

static int lua_call_handler(cst_ext_pkg_t *pkg, const char *handler,
                    const char *arg_json, int arg_as_string, call_kind_t kind,
                    char **out, int *exit_code, char *err, size_t err_sz) {
  if (out)
    *out = NULL;
  if (exit_code)
    *exit_code = 0;
  lua_inst_t *in = pkg ? pkg->state : NULL;
  if (!in || !in->L) {
    snprintf(err, err_sz, "runtime is not initialized");
    return -1;
  }
  if (pthread_mutex_lock(&in->mu) != 0) {
    snprintf(err, err_sz, "runtime lock failed");
    return -1;
  }
  lua_State *L = in->L;
  lua_settop(L, 0);
  arm(in);
  if (push_handler(in, handler, err, err_sz) != 0) {
    lua_settop(L, 0);
    pthread_mutex_unlock(&in->mu);
    return -1;
  }
  if (arg_json && arg_json[0]) {
    if (arg_as_string) {
      lua_pushstring(L, arg_json);
    } else if (!push_json_text(L, arg_json)) {
      lua_newtable(L);
    }
  } else {
    lua_newtable(L);
  }
  int rc = lua_pcall(L, 1, 1, 0);
  if (rc != LUA_OK) {
    const char *msg = lua_tostring(L, -1);
    set_call_error(in, msg, err, err_sz);
    lua_settop(L, 0);
    pthread_mutex_unlock(&in->mu);
    return -1;
  }
  int result = 0;
  if (kind == CALL_HOOK) {
    if (out) {
      int t = lua_type(L, -1);
      if (t == LUA_TNIL || t == LUA_TNONE) {
        *out = NULL;
      } else if (t == LUA_TSTRING) {
        const char *s = lua_tostring(L, -1);
        size_t n = strlen(s);
        while (n && (s[n - 1] == ' ' || s[n - 1] == '\n' || s[n - 1] == '\r'))
          n--;
        if (n >= 2 && s[0] == '{') {
          *out = strdup(s);
        } else {
          snprintf(err, err_sz, "hook handler must return a table");
          result = -1;
        }
      } else {
        *out = lua_value_json(L, -1);
        if (!*out) {
          snprintf(err, err_sz, "out of memory");
          result = -1;
        }
      }
    }
  } else if (kind == CALL_TOOL) {
    if (extract_tool_result(L, out, exit_code) != 0) {
      snprintf(err, err_sz, "out of memory");
      result = -1;
    }
  } else {
    if (out) {
      int t = lua_type(L, -1);
      if (t == LUA_TNIL || t == LUA_TNONE) {
        *out = strdup("");
      } else if (t == LUA_TSTRING) {
        *out = strdup(lua_tostring(L, -1));
      } else {
        *out = lua_value_json(L, -1);
      }
      if (!*out) {
        snprintf(err, err_sz, "out of memory");
        result = -1;
      }
    }
  }
  lua_settop(L, 0);
  pthread_mutex_unlock(&in->mu);
  return result;
}

/* ── adapter vtable ────────────────────────────────────────────────────── */

static int lua_init(cst_ext_pkg_t *pkg, char *err, size_t err_sz) {
  if (!pkg) {
    snprintf(err, err_sz, "no package");
    return -1;
  }
  lua_inst_t *in = calloc(1, sizeof(*in));
  if (!in) {
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  in->pkg = pkg;
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&in->mu, &attr);
  pthread_mutexattr_destroy(&attr);
  size_t mb = pkg->memory_mb ? pkg->memory_mb : 32;
  if (mb < 1)
    mb = 1;
  if (mb > 512)
    mb = 512;
  in->mem_limit = mb * 1024u * 1024u;
  in->timeout_ms =
      pkg->timeout_ms ? (int)pkg->timeout_ms : LUA_DEFAULT_TIMEOUT_MS;
  in->budget = pkg->instruction_budget > 0 ? pkg->instruction_budget
                                           : LUA_DEFAULT_BUDGET;
  in->L = lua_newstate(l_alloc, in);
  if (!in->L) {
    pthread_mutex_destroy(&in->mu);
    free(in);
    snprintf(err, err_sz, "cannot create Lua state");
    return -1;
  }
  *(lua_inst_t **)lua_getextraspace(in->L) = in;
  open_safe_libs(in->L);
  lua_sethook(in->L, l_hook, LUA_MASKCOUNT, LUA_HOOK_EVERY);
  /* chunks registry table */
  push_chunks(in->L);
  lua_pop(in->L, 1);
  install_hermit(in->L, in);
  pkg->state = in;
  return 0;
}

static void lua_destroy(cst_ext_pkg_t *pkg) {
  if (!pkg || !pkg->state)
    return;
  lua_inst_t *in = pkg->state;
  if (in->L)
    lua_close(in->L);
  pthread_mutex_destroy(&in->mu);
  free(in);
  pkg->state = NULL;
}

static int lua_invoke_tool(cst_ext_pkg_t *pkg, const char *handler,
                           const char *args_json, char **out, int *exit_code,
                           char *err, size_t err_sz) {
  return lua_call_handler(pkg, handler, args_json, 0, CALL_TOOL, out, exit_code, err,
                  err_sz);
}

static int lua_run_hook(cst_ext_pkg_t *pkg, const char *handler,
                        const char *event, const char *in_json, char **out_json,
                        char *err, size_t err_sz) {
  (void)event;
  return lua_call_handler(pkg, handler, in_json, 0, CALL_HOOK, out_json, NULL, err,
                  err_sz);
}

static int lua_run_command(cst_ext_pkg_t *pkg, const char *handler,
                           const char *args_json, char **out, char *err,
                           size_t err_sz) {
  return lua_call_handler(pkg, handler, args_json, 0, CALL_COMMAND, out, NULL, err,
                  err_sz);
}

static int lua_eval_prompt(cst_ext_pkg_t *pkg, const char *handler,
                           const char *in_json, char **out, char *err,
                           size_t err_sz) {
  return lua_call_handler(pkg, handler, in_json, 0, CALL_PROMPT, out, NULL, err,
                  err_sz);
}

static const cst_ext_runtime_t g_lua_runtime = {
    .name = "lua",
    .api_version = 1,
    .init = lua_init,
    .destroy = lua_destroy,
    .invoke_tool = lua_invoke_tool,
    .run_hook = lua_run_hook,
    .run_command = lua_run_command,
    .eval_prompt = lua_eval_prompt,
};

const cst_ext_runtime_t *cst_ext_runtime_builtin_lua(void) {
  return &g_lua_runtime;
}

void cst_ext_lua_register(void) {
  if (!cst_ext_runtime_find("lua"))
    cst_ext_runtime_register(&g_lua_runtime);
}
