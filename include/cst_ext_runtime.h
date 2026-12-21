#ifndef CST_EXT_RUNTIME_H
#define CST_EXT_RUNTIME_H

/*
 * Pluggable extension script runtime adapter (Hermit 1.5).
 *
 * A package (.hmpk) declares runtime.engine (default "lua"). The core keeps
 * a registry of adapters implementing this vtable; Lua 5.4 is the built-in
 * adapter. Other engines (QuickJS/WASM/external process) can be attached by
 * registering another adapter with the same JSON-oriented contract.
 *
 * All cross-boundary data is JSON text (or JSON-compatible Lua tables), so
 * contribution declarations are not bound to one language's syntax.
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CST_EXT_DIR_MAX 1024

typedef struct cst_ext_host {
  void *ud; /* adapter-opaque package context */
  /* Non-zero when the package manifest grants permission `perm`. */
  int (*has_perm)(void *ud, const char *perm);
  int (*fs_read)(void *ud, const char *rel, char **out, size_t *out_len,
                 char *err, size_t err_sz);
  int (*fs_write)(void *ud, const char *rel, const char *data, size_t len,
                  char *err, size_t err_sz);
  int (*fs_list)(void *ud, const char *rel, char **out_json, char *err,
                 size_t err_sz);
  int (*log)(void *ud, const char *msg);
  int (*settings_get)(void *ud, const char *key, char **out_json, char *err,
                      size_t err_sz);
  int (*settings_set)(void *ud, const char *key, const char *value_json,
                      char *err, size_t err_sz);
  int (*tools_list)(void *ud, char **out_json, char *err, size_t err_sz);
  int (*tools_call)(void *ud, const char *tool, const char *args_json,
                    char **out, int *exit_code, char *err, size_t err_sz);
  int (*shell_exec)(void *ud, const char *cmd, char **out, int *exit_code,
                    char *err, size_t err_sz);
  int (*net_request)(void *ud, const char *method, const char *url,
                     const char *body, char **out, long *status, char *err,
                     size_t err_sz);
  int (*modes_list)(void *ud, char **out_json, char *err, size_t err_sz);
  int (*modes_get)(void *ud, const char *id, char **out_json, char *err,
                   size_t err_sz);
  int (*session_info)(void *ud, char **out_json, char *err, size_t err_sz);
  const char *workspace;
} cst_ext_host_t;

typedef struct cst_ext_pkg {
  char id[64];
  char version[32];
  char dir[CST_EXT_DIR_MAX];
  char entry[256];
  size_t timeout_ms;
  size_t memory_mb;
  long instruction_budget;
  const cst_ext_host_t *host;
  const struct cst_ext_runtime *rt;
  void *state; /* adapter-private, e.g. lua_State wrapper */
} cst_ext_pkg_t;

typedef struct cst_ext_runtime {
  const char *name;
  int api_version;
  /* Create the isolated package instance. Must not run untrusted code
   * beyond loading the entry script if required (Lua defers chunk loading
   * until first use). Returns 0 on success. */
  int (*init)(cst_ext_pkg_t *pkg, char *err, size_t err_sz);
  void (*destroy)(cst_ext_pkg_t *pkg);
  /* Execute a tool handler. args_json is a JSON object; *out is malloc'd
   * output text and *exit_code its exit code. */
  int (*invoke_tool)(cst_ext_pkg_t *pkg, const char *handler,
                     const char *args_json, char **out, int *exit_code,
                     char *err, size_t err_sz);
  /* Run a lifecycle hook. handler is "file:func" (or "func" using entry);
   * in_json is the hook envelope; *out_json is a malloc'd answer object
   * (or NULL for silence). */
  int (*run_hook)(cst_ext_pkg_t *pkg, const char *handler, const char *event,
                  const char *in_json, char **out_json, char *err,
                  size_t err_sz);
  int (*run_command)(cst_ext_pkg_t *pkg, const char *handler,
                     const char *args_json, char **out, char *err,
                     size_t err_sz);
  int (*eval_prompt)(cst_ext_pkg_t *pkg, const char *handler,
                     const char *in_json, char **out, char *err,
                     size_t err_sz);
} cst_ext_runtime_t;

/* Register (copies the struct; name pointer must stay valid). Returns 0 on
 * success or -1 on duplicate/invalid. */
int cst_ext_runtime_register(const cst_ext_runtime_t *rt);
const cst_ext_runtime_t *cst_ext_runtime_find(const char *name);
int cst_ext_runtime_count(void);
const cst_ext_runtime_t *cst_ext_runtime_at(int i);
/* Register the built-in Lua 5.4 adapter (idempotent). */
void cst_ext_lua_register(void);
const cst_ext_runtime_t *cst_ext_runtime_builtin_lua(void);

#ifdef __cplusplus
}
#endif

#endif
