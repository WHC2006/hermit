/* The content-addressed store.
 *
 * Everything the forge produces is named by the SHA-256 of its own bytes, so
 * "build it again" is "look the hash up": a forged app that has already been
 * built is found without touching the signer, the compressor or the shell.
 *
 * On disk:
 *
 *   <root>/blobs/<sha>        immutable inputs and intermediates
 *   <root>/drv/<sha>.json     a derivation record (inputs, recipe, result)
 *   <root>/out/<sha>/app.apk  one realised app, plus its spec and manifest
 *   <root>/gc_roots/<name>    a file holding the output hash it pins
 *   <root>/slots/slot_a|b     the self-update payload slots
 *   <root>/state.json         which slot is live, and the crash counters
 *   <root>/keys/              the signer
 *
 * Every write goes to a temporary file in the same directory and is renamed
 * into place, so a reader either sees the old file or the new one: an APK
 * launched mid-forge must never read a half-written slot.
 */

#include "cst_forge.h"

#include "os_compat.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Anything POSIX-specific here (lstat, mkdir, fsync, directory listing) goes
 * through os_compat.h: the same store is written by the Windows build, and a
 * `#ifdef _WIN32` per call site is how that stays true only on one platform.
 * The one exception is fsync's fileno(), which is behind a guard below. */
#if !defined(_WIN32)
#if !defined(_POSIX_C_SOURCE) || _POSIX_C_SOURCE < 200809L
#define _POSIX_C_SOURCE 200809L
#endif
#include <unistd.h>
#endif

/* ── directories ────────────────────────────────────────────────────── */

static int mkdir_p(const char *path) { return os_mkdir_p(path, 0700); }

/** Read a whole file (malloc'd). Returns 0, or -1 when it is absent. */
static int slurp(const char *path, unsigned char **out, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return -1;
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return -1;
  }
  long size = ftell(f);
  if (size < 0) {
    fclose(f);
    return -1;
  }
  if (fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    return -1;
  }
  unsigned char *p = malloc((size_t)size + 1);
  if (!p) {
    fclose(f);
    return -1;
  }
  size_t got = fread(p, 1, (size_t)size, f);
  int bad = ferror(f);
  fclose(f);
  if (bad || got != (size_t)size) {
    free(p);
    return -1;
  }
  p[size] = 0;
  *out = p;
  *n = (size_t)size;
  return 0;
}

/** Write a file atomically: same-directory temp, fsync, rename. */
static int spit(const char *path, const void *data, size_t n) {
  char tmp[1300];
  int k = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  if (k < 0 || (size_t)k >= sizeof(tmp)) return -1;
  FILE *f = fopen(tmp, "wb");
  if (!f) return -1;
  size_t put = n ? fwrite(data, 1, n, f) : 0;
  int bad = ferror(f);
  if (!bad && fflush(f) != 0) bad = 1;
  if (!bad) {
#if defined(__linux__) || defined(__APPLE__)
    if (fsync(fileno(f)) != 0 && errno != EINVAL) bad = 1;
#endif
  }
  if (fclose(f) != 0) bad = 1;
  if (bad || put != n) {
    remove(tmp);
    return -1;
  }
  if (rename(tmp, path) != 0) {
    remove(tmp);
    return -1;
  }
  return 0;
}

static int is_hex64(const char *s) {
  if (!s) return 0;
  for (int i = 0; i < 64; i++)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
      return 0;
  return s[64] == 0;
}

/* ── open ───────────────────────────────────────────────────────────── */

int cst_forge_store_open(cst_forge_store_t *s, const char *root, char *err,
                         size_t err_sz) {
  char dummy[64];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!s || !root || !root[0]) {
    snprintf(err, err_sz, "no forge root");
    return -1;
  }
  int k = snprintf(s->root, sizeof(s->root), "%s", root);
  if (k < 0 || (size_t)k >= sizeof(s->root)) {
    snprintf(err, err_sz, "forge root path too long");
    return -1;
  }
  static const char *DIRS[] = {"blobs", "drv", "out", "gc_roots", "slots",
                               "keys"};
  for (size_t i = 0; i < sizeof(DIRS) / sizeof(DIRS[0]); i++) {
    char p[1100];
    snprintf(p, sizeof(p), "%s/%s", root, DIRS[i]);
    if (mkdir_p(p) != 0) {
      snprintf(err, err_sz, "cannot create %s", p);
      return -1;
    }
  }
  return 0;
}

/* ── blobs ──────────────────────────────────────────────────────────── */

int cst_forge_store_blob_path(const cst_forge_store_t *s, const char *hex,
                              char *out, size_t out_sz) {
  if (!s || !is_hex64(hex) || !out) return -1;
  int k = snprintf(out, out_sz, "%s/blobs/%s", s->root, hex);
  return (k < 0 || (size_t)k >= out_sz) ? -1 : 0;
}

int cst_forge_store_has(const cst_forge_store_t *s, const char *hex) {
  char p[1200];
  if (cst_forge_store_blob_path(s, hex, p, sizeof(p)) != 0) return 0;
  os_stat_t st;
  return os_stat(p, &st) == 0 && st.is_reg;
}

int cst_forge_store_put(cst_forge_store_t *s, const void *data, size_t n,
                        char hex[65], char *err, size_t err_sz) {
  char dummy[64];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!s || !data || !hex) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  cst_forge_sha256_hex(data, n, hex);
  if (cst_forge_store_has(s, hex)) return 0; /* content-addressed: same bytes */
  char p[1200];
  if (cst_forge_store_blob_path(s, hex, p, sizeof(p)) != 0) {
    snprintf(err, err_sz, "bad digest");
    return -1;
  }
  if (spit(p, data, n) != 0) {
    snprintf(err, err_sz, "cannot write %s", p);
    return -1;
  }
  return 0;
}

int cst_forge_store_get(const cst_forge_store_t *s, const char *hex,
                        unsigned char **out, size_t *n) {
  char p[1200];
  if (cst_forge_store_blob_path(s, hex, p, sizeof(p)) != 0) return -1;
  return slurp(p, out, n);
}

/* ── derivations and outputs ────────────────────────────────────────── */

int cst_forge_store_drv(cst_forge_store_t *s, const char *recipe_json,
                        char hex[65], char *err, size_t err_sz) {
  char dummy[64];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!s || !recipe_json || !hex) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  cst_forge_sha256_hex(recipe_json, strlen(recipe_json), hex);
  char p[1300];
  int k = snprintf(p, sizeof(p), "%s/drv/%s.json", s->root, hex);
  if (k < 0 || (size_t)k >= sizeof(p)) {
    snprintf(err, err_sz, "root path too long");
    return -1;
  }
  os_stat_t st;
  if (os_stat(p, &st) == 0) return 0; /* derivations are immutable too */
  if (spit(p, recipe_json, strlen(recipe_json)) != 0) {
    snprintf(err, err_sz, "cannot write derivation");
    return -1;
  }
  return 0;
}

int cst_forge_store_out(cst_forge_store_t *s, const char *hex, char *out,
                        size_t out_sz) {
  if (!s || !is_hex64(hex) || !out) return -1;
  char p[1200];
  int k = snprintf(p, sizeof(p), "%s/out/%s", s->root, hex);
  if (k < 0 || (size_t)k >= sizeof(p)) return -1;
  if (mkdir_p(p) != 0) return -1;
  k = snprintf(out, out_sz, "%s", p);
  return (k < 0 || (size_t)k >= out_sz) ? -1 : 0;
}

int cst_forge_store_root(cst_forge_store_t *s, const char *name,
                         const char *hex, char *err, size_t err_sz) {
  char dummy[64];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!s || !name || !name[0] || !is_hex64(hex)) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  /* The name becomes a file name: keep it to a conservative alphabet. */
  for (const char *p = name; *p; p++) {
    int ok = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
             (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.';
    if (!ok) {
      snprintf(err, err_sz, "invalid gc root name");
      return -1;
    }
  }
  char p[1300];
  int k = snprintf(p, sizeof(p), "%s/gc_roots/%s", s->root, name);
  if (k < 0 || (size_t)k >= sizeof(p)) {
    snprintf(err, err_sz, "root path too long");
    return -1;
  }
  if (spit(p, hex, 64) != 0) {
    snprintf(err, err_sz, "cannot write gc root");
    return -1;
  }
  return 0;
}

/** Does any gc root file name this output? */
static int rooted(const cst_forge_store_t *s, const char *hex) {
  char dir[1100];
  int k = snprintf(dir, sizeof(dir), "%s/gc_roots", s->root);
  if (k < 0 || (size_t)k >= sizeof(dir)) return 1; /* be safe: keep */
  os_dir_t *d = os_dir_open(dir);
  if (!d) return 1;
  int found = 0;
  const os_dirent_t *e;
  while (!found && (e = os_dir_next(d)) != NULL) {
    if (e->name[0] == '.' || e->is_dir) continue;
    char p[1300];
    k = snprintf(p, sizeof(p), "%s/%s", dir, e->name);
    if (k < 0 || (size_t)k >= sizeof(p)) continue;
    unsigned char *buf = NULL;
    size_t n = 0;
    if (slurp(p, &buf, &n) == 0) {
      while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
      if (n == 64 && memcmp(buf, hex, 64) == 0) found = 1;
      free(buf);
    }
  }
  os_dir_close(d);
  return found;
}

/** rm -rf one output directory (only files and nested dirs it created).
 *
 *  `remove` deletes a file and, on Windows, an empty directory; on POSIX a
 *  directory still needs rmdir, which `remove` also is there. One call covers
 *  both, and os_lstat says which kind the entry is. */
static int rm_tree(const char *path) {
  os_stat_t st;
  if (os_lstat(path, &st) != 0) return -1;
  if (!st.is_dir) return remove(path) == 0 ? 0 : -1;
  os_dir_t *d = os_dir_open(path);
  if (!d) return remove(path) == 0 ? 0 : -1;
  int rc = 0;
  const os_dirent_t *e;
  while ((e = os_dir_next(d)) != NULL) {
    char p[1400];
    int k = snprintf(p, sizeof(p), "%s/%s", path, e->name);
    if (k < 0 || (size_t)k >= sizeof(p)) {
      rc = -1;
      continue;
    }
    if (rm_tree(p) != 0) rc = -1;
  }
  os_dir_close(d);
  if (remove(path) != 0) rc = -1;
  return rc;
}

int cst_forge_store_remove(cst_forge_store_t *s, const char *hex, char *err,
                           size_t err_sz) {
  char dummy[64];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!s || !is_hex64(hex)) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  /* The root is a pin, not a copy: removing a pinned output would mean the
   * next gc quietly kept a directory that no longer exists, and the reason
   * the pin was there (this app is installed) is not something this layer
   * can know. Saying so is better than breaking the pin. */
  if (rooted(s, hex)) {
    snprintf(err, err_sz, "this app is pinned by a gc root");
    return -1;
  }
  char p[1300];
  int k = snprintf(p, sizeof(p), "%s/out/%s", s->root, hex);
  if (k < 0 || (size_t)k >= sizeof(p)) {
    snprintf(err, err_sz, "path too long");
    return -1;
  }
  os_stat_t st;
  if (os_lstat(p, &st) != 0) {
    snprintf(err, err_sz, "no such app");
    return -1;
  }
  if (rm_tree(p) != 0) {
    snprintf(err, err_sz, "cannot remove %s", p);
    return -1;
  }
  /* A derivation is what makes out/<hex> reproducible; with the output gone
   * it is a record of something that no longer exists, so it goes too. The
   * blobs it names stay: they are content-addressed and shared. */
  k = snprintf(p, sizeof(p), "%s/drv/%s.json", s->root, hex);
  if (k > 0 && (size_t)k < sizeof(p)) remove(p);
  return 0;
}

int cst_forge_store_gc(cst_forge_store_t *s, const char *keep_hex) {
  if (!s) return -1;
  char dir[1100];
  int k = snprintf(dir, sizeof(dir), "%s/out", s->root);
  if (k < 0 || (size_t)k >= sizeof(dir)) return -1;
  os_dir_t *d = os_dir_open(dir);
  if (!d) return -1;
  /* Collect first: removing while iterating is undefined on some systems. */
  char victims[128][65];
  int nv = 0;
  const os_dirent_t *e;
  while ((e = os_dir_next(d)) != NULL && nv < 128) {
    if (!is_hex64(e->name)) continue;
    if (keep_hex && strcmp(e->name, keep_hex) == 0) continue;
    if (rooted(s, e->name)) continue;
    memcpy(victims[nv++], e->name, 65);
  }
  os_dir_close(d);
  int removed = 0;
  for (int i = 0; i < nv; i++) {
    char p[1300];
    int n = snprintf(p, sizeof(p), "%s/%.64s", dir, victims[i]);
    if (n < 0 || (size_t)n >= sizeof(p)) continue;
    if (rm_tree(p) == 0) removed++;
  }
  return removed;
}

/* ── A/B slots and state.json ───────────────────────────────────────── */

static const char *SLOT[2] = {"slot_a", "slot_b"};

int cst_forge_state_read(const char *forge_root, cst_forge_state_t *st) {
  if (!forge_root || !st) return -1;
  memset(st, 0, sizeof(*st));
  char p[1200];
  snprintf(p, sizeof(p), "%s/state.json", forge_root);
  unsigned char *buf = NULL;
  size_t n = 0;
  if (slurp(p, &buf, &n) != 0) return -1;
  /* The file is written by state_write below, one key per line: a tiny
   * format, because a JSON parser here would be all edge cases and no value. */
  char *text = (char *)buf;
  char *line = text;
  while (line && *line) {
    char *nl = strchr(line, '\n');
    if (nl) *nl = 0;
    if (strncmp(line, "active=", 7) == 0) st->active = atoi(line + 7) ? 1 : 0;
    else if (strncmp(line, "generation=", 11) == 0) st->generation = atoi(line + 11);
    else if (strncmp(line, "slot=", 5) == 0) {
      snprintf(st->slot, sizeof(st->slot), "%s", line + 5);
      if (!is_hex64(st->slot)) st->slot[0] = 0;
    } else if (strncmp(line, "rolled_back=", 12) == 0)
      st->rolled_back = (char)(atoi(line + 12) ? 1 : 0);
    else if (strncmp(line, "crash_count=", 12) == 0) st->crash_count = atoi(line + 12);
    else if (strncmp(line, "last_error=", 11) == 0)
      snprintf(st->last_error, sizeof(st->last_error), "%s", line + 11);
    line = nl ? nl + 1 : NULL;
  }
  free(buf);
  return 0;
}

int cst_forge_state_write(const char *forge_root, const cst_forge_state_t *st,
                          char *err, size_t err_sz) {
  char dummy[64];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!forge_root || !st) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  char text[1400];
  int k = snprintf(text, sizeof(text),
                   "active=%d\ngeneration=%d\nslot=%s\nrolled_back=%d\n"
                   "crash_count=%d\nlast_error=%s\n",
                   st->active ? 1 : 0, st->generation,
                   is_hex64(st->slot) ? st->slot : "", st->rolled_back ? 1 : 0,
                   st->crash_count, st->last_error);
  if (k < 0 || (size_t)k >= sizeof(text)) {
    snprintf(err, err_sz, "state too large");
    return -1;
  }
  char p[1200];
  snprintf(p, sizeof(p), "%s/state.json", forge_root);
  if (spit(p, text, (size_t)k) != 0) {
    snprintf(err, err_sz, "cannot write state.json");
    return -1;
  }
  return 0;
}

int cst_forge_slot_read(const char *forge_root, unsigned char **out, size_t *n) {
  cst_forge_state_t st;
  if (cst_forge_state_read(forge_root, &st) != 0) return -1;
  char p[1200];
  snprintf(p, sizeof(p), "%s/slots/%s", forge_root, SLOT[st.active ? 1 : 0]);
  return slurp(p, out, n);
}

int cst_forge_slot_commit(const char *forge_root, const void *data, size_t n,
                          char hex[65], char *err, size_t err_sz) {
  char dummy[64];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!forge_root || !data || !n || !hex) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  cst_forge_state_t st;
  if (cst_forge_state_read(forge_root, &st) != 0) {
    memset(&st, 0, sizeof(st));
    st.active = 1; /* first boot: write into the other one */
  }
  int target = st.active ? 0 : 1;
  char p[1200];
  snprintf(p, sizeof(p), "%s/slots/%s", forge_root, SLOT[target]);
  if (spit(p, data, n) != 0) {
    snprintf(err, err_sz, "cannot write %s", p);
    return -1;
  }
  cst_forge_sha256_hex(data, n, hex);
  st.active = target;
  st.generation++;
  snprintf(st.slot, sizeof(st.slot), "%s", hex);
  st.rolled_back = 0;
  st.crash_count = 0;
  st.last_error[0] = 0;
  if (cst_forge_state_write(forge_root, &st, err, err_sz) != 0) return -1;
  return target;
}

int cst_forge_slot_rollback(const char *forge_root, const char *why, char *err,
                            size_t err_sz) {
  char dummy[64];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  cst_forge_state_t st;
  if (cst_forge_state_read(forge_root, &st) != 0) {
    snprintf(err, err_sz, "no state.json to roll back");
    return -1;
  }
  st.active = st.active ? 0 : 1;
  st.rolled_back = 1;
  if (why) snprintf(st.last_error, sizeof(st.last_error), "%s", why);
  if (cst_forge_state_write(forge_root, &st, err, err_sz) != 0) return -1;
  return st.active;
}
