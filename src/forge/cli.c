/* The three ways into the forge: the command line, the HTTP endpoint and the
 * TUI command.
 *
 * All of them come down to the same five steps — read the shell, parse the
 * spec, open the store, load the signer, build — so that sequence lives in
 * cst_forge_build_text() and each front end only decides where the bytes come
 * from and what to do with the answer (print JSON, install it, show a list).
 */

/* The default-shell probe stats files, and the store's directories are made
 * with 0700: both are POSIX, so the feature macros come first. */
#if !defined(_POSIX_C_SOURCE) || _POSIX_C_SOURCE < 200809L
#define _POSIX_C_SOURCE 200809L
#endif

#include "cst_forge.h"

#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

/** Where an install goes when this process does not own the device: the
 *  Android app registers an Intent hand-off, a desktop leaves it NULL and
 *  gets `adb`. */
static cst_forge_installer_t g_installer;
static void *g_installer_ud;

void cst_forge_set_installer(cst_forge_installer_t fn, void *ud) {
  g_installer = fn;
  g_installer_ud = ud;
}

int cst_forge_install_is_host(void) { return g_installer != NULL; }

/** Run adb without a shell: the APK path is a real path that may contain
 *  spaces, and quoting it for /bin/sh would be a way to get it wrong.
 *
 *  Through os_run_capture rather than fork/exec so the same code works on
 *  Windows, where a forged APK is installed from the desktop build just as
 *  often. The argv form keeps the path out of a shell's reach on both. */
static int run_adb(const char *serial, const char *apk_path) {
  const char *argv[9];
  int i = 0;
  argv[i++] = "adb";
  if (serial && serial[0]) {
    argv[i++] = "-s";
    argv[i++] = serial;
  }
  argv[i++] = "install";
  argv[i++] = "-r";
  argv[i++] = "-d";
  argv[i++] = apk_path;
  argv[i] = NULL;
  os_run_result_t r;
  memset(&r, 0, sizeof(r));
  int rc = os_run_capture(NULL, argv, 64 * 1024, &r);
  int code = rc == 0 ? r.exit_code : -1;
  os_run_result_free(&r);
  return code;
}

static int read_file(const char *path, unsigned char **out, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return -1;
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return -1;
  }
  long size = ftell(f);
  if (size < 0 || fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    return -1;
  }
  unsigned char *p = malloc((size_t)size + 1);
  if (!p) {
    fclose(f);
    return -1;
  }
  size_t got = fread(p, 1, (size_t)size, f);
  fclose(f);
  if (got != (size_t)size) {
    free(p);
    return -1;
  }
  p[size] = 0;
  *out = p;
  *n = (size_t)size;
  return 0;
}

/* ── the shared build ───────────────────────────────────────────────── */

int cst_forge_build_text(const char *shell_path, const char *spec_json,
                         size_t spec_n, const char *root,
                         cst_forge_result_t *res, char *err, size_t err_sz) {
  if (!shell_path || !shell_path[0] || !spec_json || !root || !root[0] ||
      !res) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  unsigned char *shell = NULL;
  size_t shell_n = 0;
  if (read_file(shell_path, &shell, &shell_n) != 0) {
    snprintf(err, err_sz, "cannot read the shell %s", shell_path);
    return -1;
  }

  cst_forge_spec_t spec;
  memset(&spec, 0, sizeof(spec));
  if (cst_forge_spec_parse(spec_json, spec_n, &spec, err, err_sz) != 0) {
    free(shell);
    return -1;
  }

  cst_forge_store_t store;
  if (cst_forge_store_open(&store, root, err, err_sz) != 0) {
    cst_forge_spec_free(&spec);
    free(shell);
    return -1;
  }

  cst_rsa_key_t key;
  if (cst_forge_key_load_or_create(root, &key, err, err_sz) != 0) {
    cst_forge_spec_free(&spec);
    free(shell);
    return -1;
  }

  int rc = cst_forge_build(&store, shell, shell_n, &spec, &key, res, err,
                           err_sz);
  cst_forge_spec_free(&spec);
  free(shell);
  return rc;
}

/* ── where the shell template lives ─────────────────────────────────── */

const char *cst_forge_default_root(char *out, size_t out_sz) {
  if (!out || out_sz < 16) return NULL;
  const char *env = hermit_getenv("FORGE_ROOT");
  if (env && env[0]) {
    int k = snprintf(out, out_sz, "%s", env);
    return (k > 0 && (size_t)k < out_sz) ? out : NULL;
  }
  const char *home = getenv("HOME");
  int k = snprintf(out, out_sz, "%s/.hermit/forge",
                   (home && home[0]) ? home : ".");
  return (k > 0 && (size_t)k < out_sz) ? out : NULL;
}

static int is_file(const char *p) {
  struct stat st;
  return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

const char *cst_forge_default_shell(char *out, size_t out_sz) {
  if (!out || out_sz < 32) return NULL;
  /* An explicit path wins even if it is wrong — that is the caller's to
   * report, and silently falling back would hide a typo behind a template
   * the user did not mean to use. */
  const char *env = hermit_getenv("FORGE_SHELL");
  if (env && env[0]) {
    int k = snprintf(out, out_sz, "%s", env);
    return (k > 0 && (size_t)k < out_sz) ? out : NULL;
  }
  /* The binary's own directory first (an installed tree keeps the template
   * beside it), then ../dist (a source tree that ran scripts/build_shell.sh).
   * Both ABIs are tried; an x86_64 emulator and an arm64 phone pick
   * different ones from the same install. */
  char dir[OS_PATH_MAX];
  if (os_exe_dir(dir, sizeof(dir)) != 0) return NULL;
  static const char *const ABI[] = {"arm64-v8a", "x86_64"};
  static const char *const SUB[] = {"", "/dist", "/../dist"};
  for (size_t s = 0; s < sizeof(SUB) / sizeof(SUB[0]); s++) {
    for (size_t a = 0; a < sizeof(ABI) / sizeof(ABI[0]); a++) {
      int k = snprintf(out, out_sz, "%s%s/forge-shell-%s.apk", dir, SUB[s],
                       ABI[a]);
      if (k > 0 && (size_t)k < out_sz && is_file(out)) return out;
    }
  }
  return NULL;
}

/* ── listing what the store holds ───────────────────────────────────── */

/** Read one `"key":"value"` out of a flat JSON object. The files here are
 *  written by us with a fixed shape, so no parser is needed — and this must
 *  not fail on a half-written or edited meta.json. */
static int json_str(const char *json, const char *key, char *out, size_t n) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\":\"", key);
  const char *p = strstr(json, pat);
  if (!p) return -1;
  p += strlen(pat);
  size_t i = 0;
  while (p[i] && p[i] != '"' && i + 1 < n) {
    out[i] = p[i];
    i++;
  }
  out[i] = 0;
  return (p[i] == '"') ? 0 : -1;
}

static int json_int(const char *json, const char *key, long *out) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char *p = strstr(json, pat);
  if (!p) return -1;
  p += strlen(pat);
  char *end = NULL;
  long v = strtol(p, &end, 10);
  if (end == p) return -1;
  *out = v;
  return 0;
}

int cst_forge_list(const char *root, cst_forge_app_t *out, int max) {
  if (!root || !root[0] || !out || max <= 0) return -1;
  char dir[1200];
  int k = snprintf(dir, sizeof(dir), "%s/out", root);
  if (k < 0 || (size_t)k >= sizeof(dir)) return -1;
  os_dir_t *d = os_dir_open(dir);
  /* A store that was never used has no out/ yet: an empty list, not an
   * error — `--forge-list` on a fresh install should say so plainly. */
  if (!d) return 0;
  int n = 0;
  const os_dirent_t *e;
  while ((e = os_dir_next(d)) != NULL && n < max) {
    if (!e->is_dir || strlen(e->name) != 64) continue;
    char meta[1300], *json = NULL;
    size_t jn = 0;
    snprintf(meta, sizeof(meta), "%s/%s/meta.json", dir, e->name);
    if (read_file(meta, (unsigned char **)&json, &jn) != 0) continue;
    cst_forge_app_t *a = &out[n];
    memset(a, 0, sizeof(*a));
    /* An app whose meta.json predates this field is still listed: the hex is
     * the directory name, which is what /api/forge/apk needs. */
    snprintf(a->out_hex, sizeof(a->out_hex), "%s", e->name);
    {
      char full[1300];
      int k2 = snprintf(full, sizeof(full), "%s/%s/app.apk", dir, e->name);
      if (k2 > 0 && (size_t)k2 < sizeof(full))
        snprintf(a->apk_path, sizeof(a->apk_path), "%s", full);
    }
    long vc = 0, bytes = 0;
    if (json_int(json, "versionCode", &vc) == 0) a->version_code = (int)vc;
    if (json_int(json, "bytes", &bytes) == 0) a->bytes = bytes;
    json_str(json, "id", a->id, sizeof(a->id));
    json_str(json, "label", a->label, sizeof(a->label));
    free(json);
    n++;
  }
  os_dir_close(d);
  return n;
}

/* ── the command line ───────────────────────────────────────────────── */

int cst_forge_cli(const char *shell_path, const char *spec_path,
                  const char *root, int install, const char *install_serial,
                  int json_out) {
  char err[512] = "";
  unsigned char *spec_text = NULL;
  size_t spec_n = 0;

  if (read_file(spec_path, &spec_text, &spec_n) != 0) {
    fprintf(stderr, "cannot read spec %s\n", spec_path);
    return 1;
  }

  cst_forge_result_t res;
  if (cst_forge_build_text(shell_path, (const char *)spec_text, spec_n, root,
                           &res, err, sizeof(err)) != 0) {
    fprintf(stderr, "forge: %s\n", err);
    free(spec_text);
    return 1;
  }
  free(spec_text);

  if (json_out) {
    printf("{\"ok\":true,\"apk\":\"%s\",\"package\":\"%s\",\"label\":\"%s\","
           "\"versionCode\":%d,\"bytes\":%ld,\"sha256\":\"%s\",\"cached\":%s}\n",
           res.apk_path, res.package, res.label, res.version_code, res.apk_bytes,
           res.out_hex, res.cached ? "true" : "false");
  } else {
    printf("%s\n", res.apk_path);
  }

  if (install) {
    /* adb is the only way to install from a desktop build, so this runs it
     * as a child process. `-d` allows a downgrade: forging the same id twice
     * keeps the versionCode, and without -d adb would refuse the reinstall. */
    int status = run_adb(install_serial, res.apk_path);
    if (status != 0) {
      fprintf(stderr, "install failed (exit %d)\n", status);
      return 1;
    }
  }
  return 0;
}

int cst_forge_cli_install(const char *apk_path, const char *serial) {
  /* A host installer is the whole point of the Android build: there is no
   * adb in the app's sandbox, and spawning one would fail after a second of
   * silence. Hand the file to the platform instead. */
  if (g_installer && apk_path && apk_path[0])
    return g_installer(apk_path, serial, g_installer_ud);
  int status = run_adb(serial, apk_path);
  if (status != 0) {
    fprintf(stderr, "install failed (exit %d)\n", status);
    return 1;
  }
  return 0;
}
