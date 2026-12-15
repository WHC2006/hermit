/* Skill packs: zip|dir + manifest.json → <config>/skills/<name>/.
 *
 * Keeps discovery (skills.c) unchanged: install only drops files where the
 * existing scanner already looks. Packs are a distribution mechanism, not a
 * second skill runtime.
 */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include "cst_skills.h"

#include <ctype.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "cst_forge.h"
#include "cst_util.h"
#include "cst_version.h"
#include "os_compat.h"

#define PACK_MAX_BYTES (8u * 1024u * 1024u)
#define PACK_DESC_MAX 512
#define MANIFEST_NAME "manifest.json"

typedef struct {
  unsigned char *data;
  size_t len;
  size_t cap;
  int overflow;
} pack_buf_t;

static void set_err(char *err, size_t err_sz, const char *msg) {
  if (err && err_sz)
    snprintf(err, err_sz, "%s", msg ? msg : "error");
}

static void set_errf(char *err, size_t err_sz, const char *fmt, const char *a) {
  if (err && err_sz)
    snprintf(err, err_sz, fmt, a ? a : "");
}

static int is_hex64(const char *s) {
  if (!s || strlen(s) != 64)
    return 0;
  for (int i = 0; i < 64; i++) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return 0;
  }
  return 1;
}

static int valid_skill_name(const char *name) {
  if (!name || !name[0] || strlen(name) >= 64)
    return 0;
  if (!isalnum((unsigned char)name[0]))
    return 0;
  for (const char *p = name; *p; p++) {
    if (isalnum((unsigned char)*p) || *p == '-' || *p == '_' || *p == '.')
      continue;
    return 0;
  }
  return 1;
}

static int looks_url(const char *s) {
  return s && (strncmp(s, "https://", 8) == 0 || strncmp(s, "http://", 7) == 0);
}

static size_t on_pack_bytes(char *p, size_t sz, size_t n, void *ud) {
  pack_buf_t *b = ud;
  size_t len = sz * n;
  if (b->overflow)
    return 0;
  if (b->len + len > PACK_MAX_BYTES) {
    b->overflow = 1;
    return 0;
  }
  if (b->len + len > b->cap) {
    size_t want = b->cap ? b->cap * 2 : 64 * 1024;
    while (want < b->len + len)
      want *= 2;
    if (want > PACK_MAX_BYTES)
      want = PACK_MAX_BYTES;
    unsigned char *nbuf = realloc(b->data, want);
    if (!nbuf) {
      b->overflow = 1;
      return 0;
    }
    b->data = nbuf;
    b->cap = want;
  }
  memcpy(b->data + b->len, p, len);
  b->len += len;
  return len;
}

static int load_url(const char *url, pack_buf_t *out, char *err, size_t err_sz) {
  memset(out, 0, sizeof(*out));
  if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) {
    set_err(err, err_sz, "only http:// and https:// URLs");
    return -1;
  }
  CURL *curl = curl_easy_init();
  if (!curl) {
    set_err(err, err_sz, "curl init failed");
    return -1;
  }
  char ua[80], errbuf[CURL_ERROR_SIZE];
  errbuf[0] = 0;
  snprintf(ua, sizeof(ua), "hermit/%s (+skills-pack)", CST_VERSION);
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
#if LIBCURL_VERSION_NUM >= 0x075500
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                   (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                   (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_pack_bytes);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
  CURLcode rc = curl_easy_perform(curl);
  long http = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
  curl_easy_cleanup(curl);
  if (out->overflow) {
    free(out->data);
    memset(out, 0, sizeof(*out));
    set_err(err, err_sz, "pack larger than 8 MiB");
    return -1;
  }
  if (rc != CURLE_OK || http >= 400 || !out->data || out->len == 0) {
    free(out->data);
    memset(out, 0, sizeof(*out));
    if (err && err_sz)
      snprintf(err, err_sz, "download failed: HTTP %ld %s", http,
               errbuf[0] ? errbuf : curl_easy_strerror(rc));
    return -1;
  }
  return 0;
}

static int load_file(const char *path, pack_buf_t *out, char *err,
                     size_t err_sz) {
  memset(out, 0, sizeof(*out));
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    set_errf(err, err_sz, "cannot open %.200s", path);
    return -1;
  }
  char tmp[8192];
  size_t n;
  while ((n = fread(tmp, 1, sizeof(tmp), fp)) > 0) {
    if (on_pack_bytes(tmp, 1, n, out) != n) {
      fclose(fp);
      free(out->data);
      memset(out, 0, sizeof(*out));
      set_err(err, err_sz, out->overflow ? "pack larger than 8 MiB"
                                         : "out of memory reading pack");
      return -1;
    }
  }
  int bad = ferror(fp);
  fclose(fp);
  if (bad || !out->data || out->len == 0) {
    free(out->data);
    memset(out, 0, sizeof(*out));
    set_errf(err, err_sz, "empty or unreadable pack %.200s", path);
    return -1;
  }
  return 0;
}

static int safe_entry_name(const char *name) {
  if (!name || !name[0] || name[0] == '/' || name[0] == '\\')
    return 0;
  if (strstr(name, ".."))
    return 0;
  for (const char *p = name; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x20 || c == '\\' || c == ':')
      return 0;
  }
  size_t n = strlen(name);
  if (n && name[n - 1] == '/')
    return 1; /* directory marker */
  return 1;
}

static int write_file_under(const char *root, const char *rel,
                            const unsigned char *data, size_t n, char *err,
                            size_t err_sz) {
  if (!safe_entry_name(rel) || (rel[0] && rel[strlen(rel) - 1] == '/')) {
    set_errf(err, err_sz, "unsafe pack path %.200s", rel);
    return -1;
  }
  char full[OS_PATH_MAX];
  if (snprintf(full, sizeof(full), "%s/%s", root, rel) >= (int)sizeof(full)) {
    set_err(err, err_sz, "pack path too long");
    return -1;
  }
  /* parent dirs */
  for (char *q = full + strlen(root) + 1; *q; q++) {
    if (*q == '/') {
      *q = 0;
      if (os_mkdir_p(full, 0700) != 0) {
        set_errf(err, err_sz, "cannot mkdir %.200s", full);
        return -1;
      }
      *q = '/';
    }
  }
  FILE *fp = fopen(full, "wb");
  if (!fp) {
    set_errf(err, err_sz, "cannot write %.200s", full);
    return -1;
  }
  if (n && fwrite(data, 1, n, fp) != n) {
    fclose(fp);
    remove(full);
    set_errf(err, err_sz, "short write %.200s", full);
    return -1;
  }
  if (fclose(fp) != 0) {
    remove(full);
    set_errf(err, err_sz, "cannot close %.200s", full);
    return -1;
  }
  return 0;
}

static int rm_tree(const char *path) {
  os_stat_t st;
  if (os_lstat(path, &st) != 0)
    return -1;
  if (!st.is_dir)
    return remove(path) == 0 ? 0 : -1;
  os_dir_t *d = os_dir_open(path);
  if (!d)
    return remove(path) == 0 ? 0 : -1;
  int rc = 0;
  const os_dirent_t *e;
  while ((e = os_dir_next(d)) != NULL) {
    char p[OS_PATH_MAX];
    if (snprintf(p, sizeof(p), "%s/%s", path, e->name) >= (int)sizeof(p)) {
      rc = -1;
      continue;
    }
    if (rm_tree(p) != 0)
      rc = -1;
  }
  os_dir_close(d);
  if (remove(path) != 0)
    rc = -1;
  return rc;
}

static int cmp_cstr(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* Content fingerprint: SHA-256 over sorted "path\\0bytes" for every file
 * except manifest.json. Used for optional manifest.sha256 checks / updates. */
static int content_fingerprint(const cst_zip_t *z, char out_hex[65], char *err,
                               size_t err_sz) {
  char *names[512];
  int nn = 0;
  for (int i = 0; i < z->n && nn < 512; i++) {
    const char *name = z->ent[i].name;
    size_t nl = strlen(name);
    if (!nl || name[nl - 1] == '/')
      continue;
    if (strcmp(name, MANIFEST_NAME) == 0)
      continue;
    if (!safe_entry_name(name)) {
      set_errf(err, err_sz, "unsafe pack path %.200s", name);
      return -1;
    }
    names[nn++] = (char *)name;
  }
  qsort(names, (size_t)nn, sizeof(names[0]), cmp_cstr);
  cst_forge_sha256_ctx ctx;
  cst_forge_sha256_init(&ctx);
  for (int i = 0; i < nn; i++) {
    const cst_zip_ent_t *e = cst_forge_zip_find(z, names[i]);
    if (!e)
      continue;
    cst_fbuf_t body;
    cst_fbuf_init(&body);
    char zerr[128];
    if (cst_forge_zip_read(z, e, &body, zerr, sizeof(zerr)) != 0) {
      cst_fbuf_free(&body);
      set_errf(err, err_sz, "cannot inflate %.200s", names[i]);
      return -1;
    }
    cst_forge_sha256_update(&ctx, names[i], strlen(names[i]) + 1);
    if (body.len)
      cst_forge_sha256_update(&ctx, body.p, body.len);
    cst_fbuf_free(&body);
  }
  unsigned char dig[32];
  cst_forge_sha256_final(&ctx, dig);
  static const char *hexd = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    out_hex[i * 2] = hexd[dig[i] >> 4];
    out_hex[i * 2 + 1] = hexd[dig[i] & 0xf];
  }
  out_hex[64] = 0;
  return 0;
}

static int parse_manifest_json(const char *json, cst_skill_pack_info_t *info,
                               char *err, size_t err_sz) {
  memset(info, 0, sizeof(*info));
  cJSON *root = cJSON_Parse(json);
  if (!root || !cJSON_IsObject(root)) {
    cJSON_Delete(root);
    set_err(err, err_sz, "manifest.json is not a JSON object");
    return -1;
  }
  const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
  const cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "version");
  const cJSON *desc = cJSON_GetObjectItemCaseSensitive(root, "description");
  const cJSON *sha = cJSON_GetObjectItemCaseSensitive(root, "sha256");
  const cJSON *origin = cJSON_GetObjectItemCaseSensitive(root, "origin");
  const cJSON *psha = cJSON_GetObjectItemCaseSensitive(root, "pack_sha256");
  if (!cJSON_IsString(name) || !name->valuestring || !name->valuestring[0]) {
    cJSON_Delete(root);
    set_err(err, err_sz, "manifest.json missing string \"name\"");
    return -1;
  }
  if (!valid_skill_name(name->valuestring)) {
    cJSON_Delete(root);
    set_err(err, err_sz,
            "manifest name must be [A-Za-z0-9][A-Za-z0-9._-]* (≤63)");
    return -1;
  }
  if (!cJSON_IsString(ver) || !ver->valuestring || !ver->valuestring[0]) {
    cJSON_Delete(root);
    set_err(err, err_sz, "manifest.json missing string \"version\"");
    return -1;
  }
  if (!cJSON_IsString(desc) || !desc->valuestring) {
    cJSON_Delete(root);
    set_err(err, err_sz, "manifest.json missing string \"description\"");
    return -1;
  }
  snprintf(info->name, sizeof(info->name), "%s", name->valuestring);
  snprintf(info->version, sizeof(info->version), "%.31s", ver->valuestring);
  size_t dl = strlen(desc->valuestring);
  if (dl > PACK_DESC_MAX)
    dl = PACK_DESC_MAX;
  if (dl >= sizeof(info->desc))
    dl = sizeof(info->desc) - 1;
  memcpy(info->desc, desc->valuestring, dl);
  info->desc[dl] = 0;
  if (cJSON_IsString(sha) && sha->valuestring && sha->valuestring[0]) {
    if (!is_hex64(sha->valuestring)) {
      cJSON_Delete(root);
      set_err(err, err_sz, "manifest sha256 must be 64 lowercase hex digits");
      return -1;
    }
    snprintf(info->sha256, sizeof(info->sha256), "%s", sha->valuestring);
  }
  if (cJSON_IsString(origin) && origin->valuestring)
    snprintf(info->origin, sizeof(info->origin), "%.511s", origin->valuestring);
  if (cJSON_IsString(psha) && psha->valuestring && is_hex64(psha->valuestring))
    snprintf(info->pack_sha256, sizeof(info->pack_sha256), "%s",
             psha->valuestring);
  cJSON_Delete(root);
  return 0;
}

static int read_installed_manifest(const char *dir, cst_skill_pack_info_t *info,
                                   char *err, size_t err_sz) {
  char path[OS_PATH_MAX];
  if (snprintf(path, sizeof(path), "%s/%s", dir, MANIFEST_NAME) >=
      (int)sizeof(path)) {
    set_err(err, err_sz, "path too long");
    return -1;
  }
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    set_err(err, err_sz, "no manifest.json in installed skill");
    return -1;
  }
  cst_buf_t b = {0};
  char tmp[4096];
  size_t n;
  while ((n = fread(tmp, 1, sizeof(tmp), fp)) > 0) {
    if (b.len + n > 64 * 1024) {
      fclose(fp);
      cst_buf_free(&b);
      set_err(err, err_sz, "manifest.json too large");
      return -1;
    }
    cst_buf_append(&b, tmp, n);
  }
  fclose(fp);
  if (!b.buf)
    cst_buf_puts(&b, "");
  int rc = parse_manifest_json(b.buf, info, err, err_sz);
  cst_buf_free(&b);
  if (rc == 0)
    snprintf(info->dir, sizeof(info->dir), "%s", dir);
  return rc;
}

static int write_installed_manifest(const char *dir,
                                    const cst_skill_pack_info_t *info,
                                    char *err, size_t err_sz) {
  cJSON *o = cJSON_CreateObject();
  if (!o) {
    set_err(err, err_sz, "out of memory");
    return -1;
  }
  cJSON_AddStringToObject(o, "name", info->name);
  cJSON_AddStringToObject(o, "version", info->version);
  cJSON_AddStringToObject(o, "description", info->desc);
  if (info->sha256[0])
    cJSON_AddStringToObject(o, "sha256", info->sha256);
  if (info->pack_sha256[0])
    cJSON_AddStringToObject(o, "pack_sha256", info->pack_sha256);
  if (info->origin[0])
    cJSON_AddStringToObject(o, "origin", info->origin);
  char *text = cJSON_Print(o);
  cJSON_Delete(o);
  if (!text) {
    set_err(err, err_sz, "out of memory");
    return -1;
  }
  int rc = write_file_under(dir, MANIFEST_NAME, (const unsigned char *)text,
                            strlen(text), err, err_sz);
  free(text);
  return rc;
}

static int skills_root(char *out, size_t n, char *err, size_t err_sz) {
  char cfg[OS_PATH_MAX];
  if (os_config_dir(cfg, sizeof(cfg)) != 0) {
    set_err(err, err_sz, "cannot resolve config dir");
    return -1;
  }
  if (snprintf(out, n, "%s/skills", cfg) >= (int)n) {
    set_err(err, err_sz, "config skills path too long");
    return -1;
  }
  return 0;
}

static int extract_zip_to(const cst_zip_t *z, const char *dest, char *err,
                          size_t err_sz) {
  int saw_skill_md = 0;
  for (int i = 0; i < z->n; i++) {
    const char *name = z->ent[i].name;
    size_t nl = strlen(name);
    if (!nl)
      continue;
    if (!safe_entry_name(name)) {
      set_errf(err, err_sz, "unsafe pack path %.200s", name);
      return -1;
    }
    if (name[nl - 1] == '/') {
      char dir[OS_PATH_MAX];
      if (snprintf(dir, sizeof(dir), "%s/%.*s", dest, (int)(nl - 1), name) >=
          (int)sizeof(dir)) {
        set_err(err, err_sz, "pack path too long");
        return -1;
      }
      if (os_mkdir_p(dir, 0700) != 0) {
        set_errf(err, err_sz, "cannot mkdir %.200s", dir);
        return -1;
      }
      continue;
    }
    if (strcmp(name, MANIFEST_NAME) == 0)
      continue; /* rewritten with origin / pack_sha256 after extract */
    if (strcmp(name, "SKILL.md") == 0)
      saw_skill_md = 1;
    cst_fbuf_t body;
    cst_fbuf_init(&body);
    char zerr[128];
    if (cst_forge_zip_read(z, &z->ent[i], &body, zerr, sizeof(zerr)) != 0) {
      cst_fbuf_free(&body);
      set_errf(err, err_sz, "cannot inflate %.200s", name);
      return -1;
    }
    if (write_file_under(dest, name, body.p, body.len, err, err_sz) != 0) {
      cst_fbuf_free(&body);
      return -1;
    }
    cst_fbuf_free(&body);
  }
  if (!saw_skill_md) {
    set_err(err, err_sz, "pack has no SKILL.md at the archive root");
    return -1;
  }
  return 0;
}

static int install_from_zip_bytes(const unsigned char *data, size_t len,
                                  const char *source,
                                  const char *expect_pack_sha256, int replace,
                                  cst_skill_pack_info_t *out, char *err,
                                  size_t err_sz) {
  char pack_hex[65];
  cst_forge_sha256_hex(data, len, pack_hex);
  if (expect_pack_sha256 && expect_pack_sha256[0]) {
    if (!is_hex64(expect_pack_sha256)) {
      set_err(err, err_sz, "expected pack sha256 must be 64 lowercase hex");
      return -1;
    }
    if (strcmp(expect_pack_sha256, pack_hex) != 0) {
      set_err(err, err_sz, "pack sha256 mismatch");
      return -1;
    }
  }

  cst_zip_t z;
  if (cst_forge_zip_open(&z, data, len) != 0) {
    set_err(err, err_sz, "not a valid zip skill pack");
    return -1;
  }
  const cst_zip_ent_t *me = cst_forge_zip_find(&z, MANIFEST_NAME);
  if (!me) {
    cst_forge_zip_close(&z);
    set_err(err, err_sz, "pack missing root manifest.json");
    return -1;
  }
  cst_fbuf_t mbuf;
  cst_fbuf_init(&mbuf);
  char zerr[128];
  if (cst_forge_zip_read(&z, me, &mbuf, zerr, sizeof(zerr)) != 0) {
    cst_fbuf_free(&mbuf);
    cst_forge_zip_close(&z);
    set_err(err, err_sz, "cannot read manifest.json");
    return -1;
  }
  /* Ensure NUL for cJSON */
  if (cst_fbuf_put(&mbuf, "", 1) != 0) {
    cst_fbuf_free(&mbuf);
    cst_forge_zip_close(&z);
    set_err(err, err_sz, "out of memory");
    return -1;
  }
  cst_skill_pack_info_t info;
  if (parse_manifest_json((const char *)mbuf.p, &info, err, err_sz) != 0) {
    cst_fbuf_free(&mbuf);
    cst_forge_zip_close(&z);
    return -1;
  }
  cst_fbuf_free(&mbuf);

  char fp[65];
  if (content_fingerprint(&z, fp, err, err_sz) != 0) {
    cst_forge_zip_close(&z);
    return -1;
  }
  if (info.sha256[0] && strcmp(info.sha256, fp) != 0) {
    cst_forge_zip_close(&z);
    set_err(err, err_sz, "manifest sha256 does not match pack contents");
    return -1;
  }
  if (!info.sha256[0])
    snprintf(info.sha256, sizeof(info.sha256), "%s", fp);
  snprintf(info.pack_sha256, sizeof(info.pack_sha256), "%s", pack_hex);
  if (source && source[0])
    snprintf(info.origin, sizeof(info.origin), "%.511s", source);

  char root[OS_PATH_MAX], dest[OS_PATH_MAX], tmp[OS_PATH_MAX];
  if (skills_root(root, sizeof(root), err, err_sz) != 0) {
    cst_forge_zip_close(&z);
    return -1;
  }
  if (os_mkdir_p(root, 0700) != 0) {
    cst_forge_zip_close(&z);
    set_err(err, err_sz, "cannot create config skills dir");
    return -1;
  }
  if (snprintf(dest, sizeof(dest), "%s/%s", root, info.name) >=
      (int)sizeof(dest)) {
    cst_forge_zip_close(&z);
    set_err(err, err_sz, "skill install path too long");
    return -1;
  }
  os_stat_t st;
  int exists = os_stat(dest, &st) == 0 && st.is_dir;
  if (exists && !replace) {
    cst_forge_zip_close(&z);
    set_errf(err, err_sz,
             "skill %.60s already installed (use /skills update)", info.name);
    return -1;
  }
  if (snprintf(tmp, sizeof(tmp), "%s/.%s.pack-tmp", root, info.name) >=
      (int)sizeof(tmp)) {
    cst_forge_zip_close(&z);
    set_err(err, err_sz, "skill temp path too long");
    return -1;
  }
  rm_tree(tmp);
  if (os_mkdir_p(tmp, 0700) != 0) {
    cst_forge_zip_close(&z);
    set_err(err, err_sz, "cannot create temp install dir");
    return -1;
  }
  if (extract_zip_to(&z, tmp, err, err_sz) != 0) {
    rm_tree(tmp);
    cst_forge_zip_close(&z);
    return -1;
  }
  cst_forge_zip_close(&z);
  if (write_installed_manifest(tmp, &info, err, err_sz) != 0) {
    rm_tree(tmp);
    return -1;
  }
  if (exists)
    rm_tree(dest);
  if (os_rename_replace(tmp, dest) != 0) {
    rm_tree(tmp);
    set_err(err, err_sz, "cannot move installed skill into place");
    return -1;
  }
  snprintf(info.dir, sizeof(info.dir), "%s", dest);
  if (out)
    *out = info;
  return 0;
}

/* Build a zip in memory from a directory pack so fingerprint + install share
 * one path. */
static int dir_to_zip_bytes(const char *dir, pack_buf_t *out, char *err,
                            size_t err_sz) {
  char paths[256][OS_PATH_MAX];
  int npaths = 0;
  /* BFS-ish walk via recursive helper collecting relative paths. */
  typedef struct {
    char dir[OS_PATH_MAX];
    char rel[OS_PATH_MAX];
  } frame_t;
  frame_t stack[64];
  int sp = 0;
  snprintf(stack[0].dir, sizeof(stack[0].dir), "%s", dir);
  stack[0].rel[0] = 0;
  sp = 1;
  while (sp > 0) {
    frame_t f = stack[--sp];
    os_dir_t *d = os_dir_open(f.dir);
    if (!d) {
      set_errf(err, err_sz, "cannot open %.200s", f.dir);
      return -1;
    }
    const os_dirent_t *e;
    while ((e = os_dir_next(d)) != NULL) {
      char from[OS_PATH_MAX], crel[OS_PATH_MAX];
      if (snprintf(from, sizeof(from), "%s/%s", f.dir, e->name) >=
              (int)sizeof(from) ||
          snprintf(crel, sizeof(crel), "%s%s%s", f.rel, f.rel[0] ? "/" : "",
                   e->name) >= (int)sizeof(crel)) {
        os_dir_close(d);
        set_err(err, err_sz, "path too long");
        return -1;
      }
      if (!safe_entry_name(crel)) {
        os_dir_close(d);
        set_errf(err, err_sz, "unsafe path %.200s", crel);
        return -1;
      }
      os_stat_t st;
      if (os_lstat(from, &st) != 0) {
        os_dir_close(d);
        set_errf(err, err_sz, "cannot stat %.200s", from);
        return -1;
      }
      if (st.is_link) {
        os_dir_close(d);
        set_err(err, err_sz, "skill pack directories must not contain symlinks");
        return -1;
      }
      if (st.is_dir) {
        if (sp >= 64) {
          os_dir_close(d);
          set_err(err, err_sz, "skill directory too deep");
          return -1;
        }
        snprintf(stack[sp].dir, sizeof(stack[sp].dir), "%s", from);
        snprintf(stack[sp].rel, sizeof(stack[sp].rel), "%s", crel);
        sp++;
      } else if (st.is_reg) {
        if (npaths >= 256) {
          os_dir_close(d);
          set_err(err, err_sz, "too many files in skill pack");
          return -1;
        }
        snprintf(paths[npaths++], sizeof(paths[0]), "%s", crel);
      }
    }
    os_dir_close(d);
  }

  cst_zip_new_ent_t *ents = calloc((size_t)npaths, sizeof(*ents));
  unsigned char **owned = calloc((size_t)npaths, sizeof(*owned));
  if (!ents || !owned) {
    free(ents);
    free(owned);
    set_err(err, err_sz, "out of memory");
    return -1;
  }
  int ok = 1;
  for (int i = 0; i < npaths; i++) {
    char from[OS_PATH_MAX];
    if (snprintf(from, sizeof(from), "%s/%s", dir, paths[i]) >=
        (int)sizeof(from)) {
      set_err(err, err_sz, "path too long");
      ok = 0;
      break;
    }
    FILE *fp = fopen(from, "rb");
    if (!fp) {
      set_errf(err, err_sz, "cannot read %.200s", from);
      ok = 0;
      break;
    }
    cst_buf_t b = {0};
    char tmp[8192];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), fp)) > 0)
      cst_buf_append(&b, tmp, n);
    fclose(fp);
    owned[i] = (unsigned char *)(b.buf ? b.buf : calloc(1, 1));
    if (!owned[i]) {
      set_err(err, err_sz, "out of memory");
      ok = 0;
      break;
    }
    ents[i].name = paths[i];
    ents[i].data = owned[i];
    ents[i].len = b.buf ? b.len : 0;
    ents[i].deflate = 1;
  }
  cst_fbuf_t zip;
  cst_fbuf_init(&zip);
  if (ok) {
    char zerr[128];
    if (cst_forge_zip_write(&zip, ents, npaths, zerr, sizeof(zerr)) != 0) {
      set_errf(err, err_sz, "zip write failed: %.100s", zerr);
      ok = 0;
    }
  }
  for (int i = 0; i < npaths; i++)
    free(owned[i]);
  free(owned);
  free(ents);
  if (!ok) {
    cst_fbuf_free(&zip);
    return -1;
  }
  memset(out, 0, sizeof(*out));
  out->data = zip.p;
  out->len = zip.len;
  out->cap = zip.cap;
  /* steal: do not free zip.p */
  return 0;
}

static int install_from_dir(const char *dir, const char *source, int replace,
                            cst_skill_pack_info_t *out, char *err,
                            size_t err_sz) {
  pack_buf_t zip;
  if (dir_to_zip_bytes(dir, &zip, err, err_sz) != 0)
    return -1;
  int rc = install_from_zip_bytes(zip.data, zip.len, source, NULL, replace, out,
                                  err, err_sz);
  free(zip.data);
  return rc;
}

int cst_skills_pack_install(const char *source, const char *expect_pack_sha256,
                            cst_skill_pack_info_t *out, char *err,
                            size_t err_sz) {
  char dummy[128];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!source || !source[0]) {
    set_err(err, err_sz, "missing pack source (path or URL)");
    return -1;
  }
  if (looks_url(source)) {
    pack_buf_t buf;
    if (load_url(source, &buf, err, err_sz) != 0)
      return -1;
    int rc = install_from_zip_bytes(buf.data, buf.len, source,
                                    expect_pack_sha256, 0, out, err, err_sz);
    free(buf.data);
    return rc;
  }
  os_stat_t st;
  if (os_stat(source, &st) != 0) {
    set_errf(err, err_sz, "no such file or directory: %.200s", source);
    return -1;
  }
  if (st.is_dir)
    return install_from_dir(source, source, 0, out, err, err_sz);
  pack_buf_t buf;
  if (load_file(source, &buf, err, err_sz) != 0)
    return -1;
  int rc = install_from_zip_bytes(buf.data, buf.len, source, expect_pack_sha256,
                                  0, out, err, err_sz);
  free(buf.data);
  return rc;
}

static int installed_dir_for_name(const char *name, char *out, size_t n,
                                  char *err, size_t err_sz) {
  if (!valid_skill_name(name)) {
    set_err(err, err_sz, "invalid skill name");
    return -1;
  }
  char root[OS_PATH_MAX];
  if (skills_root(root, sizeof(root), err, err_sz) != 0)
    return -1;
  if (snprintf(out, n, "%s/%s", root, name) >= (int)n) {
    set_err(err, err_sz, "path too long");
    return -1;
  }
  os_stat_t st;
  if (os_stat(out, &st) != 0 || !st.is_dir) {
    set_errf(err, err_sz, "skill %.60s is not installed in the config dir",
             name);
    return -1;
  }
  return 0;
}

int cst_skills_pack_update(const char *name_or_source,
                           const char *expect_pack_sha256,
                           cst_skill_pack_info_t *out, char *err,
                           size_t err_sz) {
  char dummy[128];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!name_or_source || !name_or_source[0]) {
    set_err(err, err_sz, "missing skill name or pack source");
    return -1;
  }

  const char *source = name_or_source;
  char origin_buf[512];
  origin_buf[0] = 0;

  if (!looks_url(name_or_source)) {
    os_stat_t st;
    int is_path = os_stat(name_or_source, &st) == 0;
    if (!is_path) {
      /* Treat as installed skill name → re-fetch origin. */
      char dir[OS_PATH_MAX];
      if (installed_dir_for_name(name_or_source, dir, sizeof(dir), err,
                                 err_sz) != 0)
        return -1;
      cst_skill_pack_info_t cur;
      if (read_installed_manifest(dir, &cur, err, err_sz) != 0)
        return -1;
      if (!cur.origin[0]) {
        set_err(err, err_sz,
                "installed skill has no origin; pass a URL or path to update");
        return -1;
      }
      snprintf(origin_buf, sizeof(origin_buf), "%s", cur.origin);
      source = origin_buf;
    }
  }

  /* Ensure something of this pack name is already installed when source is
   * a URL/path: peek name from the pack, then replace. */
  pack_buf_t buf;
  memset(&buf, 0, sizeof(buf));
  int from_dir = 0;
  if (looks_url(source)) {
    if (load_url(source, &buf, err, err_sz) != 0)
      return -1;
  } else {
    os_stat_t st;
    if (os_stat(source, &st) != 0) {
      set_errf(err, err_sz, "no such file or directory: %.200s", source);
      return -1;
    }
    if (st.is_dir) {
      from_dir = 1;
      if (dir_to_zip_bytes(source, &buf, err, err_sz) != 0)
        return -1;
    } else if (load_file(source, &buf, err, err_sz) != 0)
      return -1;
  }

  cst_zip_t z;
  if (cst_forge_zip_open(&z, buf.data, buf.len) != 0) {
    free(buf.data);
    set_err(err, err_sz, "not a valid zip skill pack");
    return -1;
  }
  const cst_zip_ent_t *me = cst_forge_zip_find(&z, MANIFEST_NAME);
  if (!me) {
    cst_forge_zip_close(&z);
    free(buf.data);
    set_err(err, err_sz, "pack missing root manifest.json");
    return -1;
  }
  cst_fbuf_t mbuf;
  cst_fbuf_init(&mbuf);
  char zerr[128];
  if (cst_forge_zip_read(&z, me, &mbuf, zerr, sizeof(zerr)) != 0 ||
      cst_fbuf_put(&mbuf, "", 1) != 0) {
    cst_fbuf_free(&mbuf);
    cst_forge_zip_close(&z);
    free(buf.data);
    set_err(err, err_sz, "cannot read manifest.json");
    return -1;
  }
  cst_skill_pack_info_t peek;
  if (parse_manifest_json((const char *)mbuf.p, &peek, err, err_sz) != 0) {
    cst_fbuf_free(&mbuf);
    cst_forge_zip_close(&z);
    free(buf.data);
    return -1;
  }
  cst_fbuf_free(&mbuf);
  cst_forge_zip_close(&z);

  char dest[OS_PATH_MAX];
  if (installed_dir_for_name(peek.name, dest, sizeof(dest), err, err_sz) != 0) {
    free(buf.data);
    return -1;
  }

  int rc = install_from_zip_bytes(buf.data, buf.len, source,
                                  from_dir ? NULL : expect_pack_sha256, 1, out,
                                  err, err_sz);
  free(buf.data);
  return rc;
}

int cst_skills_pack_list(cst_skill_pack_info_t *out, int max) {
  if (!out || max <= 0)
    return 0;
  char root[OS_PATH_MAX], err[64];
  if (skills_root(root, sizeof(root), err, sizeof(err)) != 0)
    return 0;
  os_dir_t *d = os_dir_open(root);
  if (!d)
    return 0;
  int n = 0;
  const os_dirent_t *e;
  while (n < max && (e = os_dir_next(d)) != NULL) {
    if (e->name[0] == '.')
      continue;
    char dir[OS_PATH_MAX];
    if (snprintf(dir, sizeof(dir), "%s/%s", root, e->name) >= (int)sizeof(dir))
      continue;
    os_stat_t st;
    if (os_stat(dir, &st) != 0 || !st.is_dir)
      continue;
    char mpath[OS_PATH_MAX];
    if (snprintf(mpath, sizeof(mpath), "%s/%s", dir, MANIFEST_NAME) >=
        (int)sizeof(mpath))
      continue;
    if (os_stat(mpath, &st) != 0 || !st.is_reg)
      continue;
    if (read_installed_manifest(dir, &out[n], err, sizeof(err)) == 0)
      n++;
  }
  os_dir_close(d);
  /* sort by name */
  for (int i = 1; i < n; i++) {
    for (int j = i; j > 0 && strcmp(out[j - 1].name, out[j].name) > 0; j--) {
      cst_skill_pack_info_t tmp = out[j];
      out[j] = out[j - 1];
      out[j - 1] = tmp;
    }
  }
  return n;
}
