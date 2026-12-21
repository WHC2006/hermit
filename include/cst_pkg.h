#ifndef CST_PKG_H
#define CST_PKG_H

/*
 * Hermit Package (.hmpk) manager — C API shared by CLI, TUI, WebUI and
 * Android JNI. See docs/hmpk.md for the format specification.
 */

#include "cst_plugins.h" /* hook types shared with legacy plugins */
#include "os_compat.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CST_PKG_MAX 64
#define CST_PKG_ERR_LEN 240
#define CST_PKG_MAX_BYTES (32u * 1024u * 1024u)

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
  char dir[OS_PATH_MAX];
} cst_pkg_info_t;

/* Validate archive bytes and return a JSON summary (malloc'd, caller frees).
 * Returns NULL and fills err on validation failure. */
char *cst_pkg_inspect_json(const unsigned char *data, size_t len, char *err,
                           size_t err_sz);
char *cst_pkg_inspect_file_json(const char *path, char *err, size_t err_sz);

/* Validate archive bytes only. 0 when valid; sha256_out optional 65 bytes. */
int cst_pkg_validate(const unsigned char *data, size_t len, char *sha256_out,
                     char *err, size_t err_sz);

/* Install from bytes. Requires yes=1 (explicit confirmation). expect_sha may
 * be NULL; when set it must match the archive SHA-256. Returns 0 on success.
 * On update the previous version is kept under <config>/packages/.backup-<id>. */
int cst_pkg_install_bytes(const unsigned char *data, size_t len,
                          const char *origin, const char *expect_sha, int yes,
                          char *err, size_t err_sz);
int cst_pkg_install_file(const char *path, const char *expect_sha, int yes,
                         char *err, size_t err_sz);

int cst_pkg_list(cst_pkg_info_t *out, int max);
/* Inspect an installed package by id (renders its manifest as JSON). */
char *cst_pkg_get_json(const char *id, char *err, size_t err_sz);
/* All installed packages as a JSON array. */
char *cst_pkg_list_json(void);

int cst_pkg_enable(const char *id, int on, char *err, size_t err_sz);
int cst_pkg_remove(const char *id, int purge, char *err, size_t err_sz);
/* Re-read registry and reload enabled packages using the last workspace
 * passed to cst_packages_load(); also used after install/enable/disable. */
void cst_pkg_reload(void);

/* Load enabled packages and register their contributions (tools, skills,
 * modes, prompt blocks, hooks, commands). Workspace packages are not
 * supported in v1; legacy plugin/skill pack paths stay in extensions.c. */
void cst_packages_load(const char *workspace, int trusted);
void cst_packages_unload(void);

/* --- contributions used by the rest of the engine ----------------------- */

/* Prompt blocks contributed by enabled packages, matching mode (NULL/"" =
 * all). prepend=1 selects position "prepend", 0 selects "append". Returns
 * malloc'd text or NULL. */
char *cst_pkg_prompt_blocks(const char *mode, int prepend);

/* Hook bus integration. cst_pkg_hooks_armed/run combine legacy plugin hooks
 * (delegating to cst_plugin_hook_run) with package Lua hooks. */
int cst_pkg_hooks_armed(cst_plugin_hook_t h);
int cst_pkg_hooks_run(cst_plugin_hook_t h, const cst_plugin_hook_in_t *in,
                      cst_plugin_hook_out_t *out);

/* Package commands. */
int cst_pkg_command_count(void);
int cst_pkg_command_at(int i, const char **package_id, const char **name,
                       const char **desc);
int cst_pkg_run_command(const char *pkg_id, const char *name, int argc,
                        char **argv, char **out, char *err, size_t err_sz);

/* Build a .hmpk from a directory (authoring tool). */
int cst_pkg_build_dir(const char *dir, const char *out_path, char *err,
                      size_t err_sz);

/* Store an arbitrary uploaded archive for later install by SHA-256 token.
 * Returns 0 and fills sha_out (65 bytes). */
int cst_pkg_stage_upload(const unsigned char *data, size_t len,
                         const char *name, char *sha_out, char *err,
                         size_t err_sz);
/* Install a previously staged upload by its SHA-256 token. */
int cst_pkg_install_staged(const char *sha, int yes, char *err, size_t err_sz);

/* Desktop CLI entry: `hermit package <args>` (implemented in src/pkg_cli.c). */
int cst_pkg_cli_main(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif
