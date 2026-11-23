/* The orchestrator: a spec JSON in, an installable APK out.
 *
 * The steps, and why each one is where it is:
 *
 *   1. parse the spec         id, label, versionCode; the rest is opaque
 *   2. derive the package     from the id, at a fixed width
 *   3. hash the identity      (shell, spec, key) -> the output address
 *   4. short-circuit          if out/<hash>/app.apk exists, that is the answer
 *   5. patch the manifest     in place: package, label, versionCode
 *   6. draw the icon          from the id, so it is reproducible
 *   7. copy the shell         every entry but the ones replaced here
 *   8. sign (v2)              the app is installable, not just zipped
 *   9. store it               out/<hash>/, plus a derivation record
 *
 * Step 4 is why the store exists: forging is a pure function of its inputs,
 * so a second ask for the same app must not cost a second key operation.
 */

#include "cst_forge.h"

#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** strdup is POSIX; the forge also runs on Windows, so copy explicitly. */
static char *dup_str(const char *s) {
  size_t n = strlen(s) + 1;
  char *p = malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}

/* ── identity ───────────────────────────────────────────────────────── */

int cst_forge_package_for(const char *id, char out[128]) {
  if (!id || !id[0]) return -1;
  unsigned char h[32];
  cst_forge_sha256(id, strlen(id), h);
  /* The last segment must start with a letter — Android rejects a package
   * whose segments begin with a digit — so the hex suffix is prefixed with
   * 'a' and shortened to keep the total at 43 bytes. That still leaves 92
   * bits of separation between two ids. */
  static const char HEXD[] = "0123456789abcdef";
  char suffix[25];
  suffix[0] = 'a';
  for (int i = 0; i < 11; i++) {
    suffix[1 + i * 2] = HEXD[h[i] >> 4];
    suffix[2 + i * 2] = HEXD[h[i] & 0xf];
  }
  suffix[23] = 0;
  int k = snprintf(out, 128, "xyz.whcself.hermit.%s", suffix);
  return (k < 0 || k >= 128) ? -1 : 0;
}

/* ── the spec ───────────────────────────────────────────────────────── */

static int id_ok(const char *id) {
  size_t n = strlen(id);
  if (n < 1 || n > 47) return 0;
  for (size_t i = 0; i < n; i++) {
    char c = id[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
      return 0;
  }
  return 1;
}

int cst_forge_spec_parse(const char *json, size_t n, cst_forge_spec_t *out,
                         char *err, size_t err_sz) {
  char dummy[160];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!json || !out || n == 0 || n > 1024 * 1024) {
    snprintf(err, err_sz, "empty or oversized spec");
    return -1;
  }
  memset(out, 0, sizeof(*out));

  cJSON *root = cJSON_ParseWithLength(json, n);
  if (!root) {
    snprintf(err, err_sz, "spec is not valid JSON");
    return -1;
  }
  int rc = -1;
  const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
  const cJSON *label = cJSON_GetObjectItemCaseSensitive(root, "label");
  const cJSON *vc = cJSON_GetObjectItemCaseSensitive(root, "versionCode");
  const cJSON *frozen = cJSON_GetObjectItemCaseSensitive(root, "frozen");

  if (!cJSON_IsString(id) || !id->valuestring[0]) {
    snprintf(err, err_sz, "spec needs a string \"id\"");
    goto done;
  }
  if (!id_ok(id->valuestring)) {
    snprintf(err, err_sz,
             "\"id\" must be 1-47 chars of a-z, 0-9 and '-'");
    goto done;
  }
  snprintf(out->id, sizeof(out->id), "%s", id->valuestring);

  if (label && !cJSON_IsString(label)) {
    snprintf(err, err_sz, "\"label\" must be a string");
    goto done;
  }
  const char *lbl = cJSON_IsString(label) ? label->valuestring : out->id;
  /* The slot holds UTF-16 units, not bytes: a Chinese label may be far
   * longer in bytes than the 32-unit slot and still fit with room to spare,
   * so counting strlen() would reject names that the manifest can hold. */
  size_t lbl_units = cst_forge_utf16_units(lbl);
  if (!lbl[0] || lbl_units == (size_t)-1 || lbl_units > 31) {
    snprintf(err, err_sz,
             "\"label\" must be 1-31 characters of valid UTF-8");
    goto done;
  }
  /* The label lives in a fixed 32-unit slot, so keep it there. */
  snprintf(out->label, sizeof(out->label), "%s", lbl);

  out->version_code = 1;
  if (vc) {
    if (!cJSON_IsNumber(vc)) {
      snprintf(err, err_sz, "\"versionCode\" must be a number");
      goto done;
    }
    double d = vc->valuedouble;
    if (d < 1 || d > 2100000000.0) {
      snprintf(err, err_sz, "\"versionCode\" out of range");
      goto done;
    }
    out->version_code = (int)d;
  }
  out->frozen = cJSON_IsTrue(frozen) ? 1 : 0;

  out->spec_json = malloc(n + 1);
  if (!out->spec_json) {
    snprintf(err, err_sz, "out of memory");
    goto done;
  }
  memcpy(out->spec_json, json, n);
  out->spec_json[n] = 0;
  rc = 0;

done:
  cJSON_Delete(root);
  if (rc != 0) cst_forge_spec_free(out);
  return rc;
}

void cst_forge_spec_free(cst_forge_spec_t *s) {
  if (!s) return;
  free(s->spec_json);
  s->spec_json = NULL;
}

/* ── archive assembly ───────────────────────────────────────────────── */

/** The shell's manifest icon is a resource reference; replacing the PNG at
 *  the shell's own path is what makes the launcher show the forged one. */
#define ICON_PATH "res/mipmap/ic_launcher.png"
#define SPEC_PATH "assets/forge/spec.json"

/** Start entry `*n` with a copy of `s` as its name. The data pointer stays
 *  NULL until own_bytes fills it, so the failure path can free a half-built
 *  entry without a special case. */
static int owner_take(cst_zip_new_ent_t *list, char **owned_name, int *n,
                      const char *s) {
  char *copy = dup_str(s);
  if (!copy) return -1;
  owned_name[*n] = copy;
  list[*n].name = copy;
  list[*n].data = NULL;
  list[*n].len = 0;
  list[*n].deflate = 1;
  return 0;
}

/** Take a copy of `bytes` as entry ownership slot `slot`. */
static unsigned char *own_bytes(unsigned char **slot, const unsigned char *bytes,
                                size_t n) {
  unsigned char *copy = malloc(n ? n : 1);
  if (!copy) return NULL;
  if (n) memcpy(copy, bytes, n);
  *slot = copy;
  return copy;
}

int cst_forge_entries_for(cst_zip_t *shell, const unsigned char *manifest,
                          size_t manifest_n, const unsigned char *icon,
                          size_t icon_n, const char *spec_json,
                          cst_zip_new_ent_t **ents, char *err, size_t err_sz) {
  char dummy[256];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!shell || !manifest || !icon || !spec_json || !ents) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  err[0] = 0;

  /* One entry per shell entry, plus the spec asset when the shell has none.
   * Every entry's name and data are owned, which is what makes the failure
   * path below a plain loop. */
  int cap = shell->n + 2;
  cst_zip_new_ent_t *list = calloc((size_t)cap, sizeof(*list));
  char **owned_name = calloc((size_t)cap, sizeof(*owned_name));
  unsigned char **owned_data = calloc((size_t)cap, sizeof(*owned_data));
  int n = 0;
  if (!list || !owned_name || !owned_data) {
    snprintf(err, err_sz, "out of memory");
    goto fail;
  }

  const size_t spec_n = strlen(spec_json);
  for (int i = 0; i < shell->n; i++) {
    const cst_zip_ent_t *e = &shell->ent[i];
    /* A stale signature must not survive: v2 is the only scheme here, and a
     * leftover SF file claiming v2 would make the verifier reject the new
     * block. */
    if (strncmp(e->name, "META-INF/", 9) == 0) continue;
    /* Directory entries (lib/, lib/arm64-v8a/) hold no bytes and exist only
     * because the zip writer that made the shell emitted them. An APK does
     * not need them — the package manager creates the paths it unpacks — and
     * carrying them means carrying a zero-length payload, which reads back as
     * a NULL buffer and would look like an allocation failure below. */
    if (e->size == 0 && e->name[strlen(e->name) - 1] == '/') continue;

    owner_take(list, owned_name, &n, e->name);

    if (strcmp(e->name, "AndroidManifest.xml") == 0) {
      list[n].data = own_bytes(owned_data + n, manifest, manifest_n);
      list[n].len = manifest_n;
      list[n].deflate = 1;
    } else if (strcmp(e->name, ICON_PATH) == 0) {
      list[n].data = own_bytes(owned_data + n, icon, icon_n);
      list[n].len = icon_n;
      list[n].deflate = 0; /* PNG is already compressed */
    } else if (strcmp(e->name, SPEC_PATH) == 0) {
      list[n].data = own_bytes(owned_data + n, (const unsigned char *)spec_json,
                               spec_n);
      list[n].len = spec_n;
      list[n].deflate = 1;
    } else {
      cst_fbuf_t out;
      char rerr[160];
      if (cst_forge_zip_read(shell, e, &out, rerr, sizeof(rerr)) != 0) {
        /* The name was already taken above; give it back before failing. */
        n++;
        snprintf(err, err_sz, "%s: %s", e->name, rerr);
        goto fail;
      }
      list[n].data = out.p; /* ownership moves to the list */
      list[n].len = out.len;
      owned_data[n] = out.p;
      /* resources.arsc must stay uncompressed: since targetSdk 30 the package
       * manager refuses an APK whose resource table is deflated. */
      list[n].deflate = strcmp(e->name, "resources.arsc") == 0 ? 0 : 1;
    }
    if (!list[n].data) {
      n++;
      snprintf(err, err_sz, "out of memory");
      goto fail;
    }
    n++;
  }

  /* The shell must carry both files the forge replaces. */
  int have_manifest = 0, have_icon = 0, have_spec = 0;
  for (int i = 0; i < n; i++) {
    if (strcmp(list[i].name, "AndroidManifest.xml") == 0) have_manifest = 1;
    if (strcmp(list[i].name, ICON_PATH) == 0) have_icon = 1;
    if (strcmp(list[i].name, SPEC_PATH) == 0) have_spec = 1;
  }
  if (!have_manifest) {
    snprintf(err, err_sz, "shell has no AndroidManifest.xml");
    goto fail;
  }
  if (!have_icon) {
    /* A shell without this exact path would ship an icon resource that
     * resolves to its own placeholder, so say so instead of silently
     * producing an app whose launcher tile belongs to the shell. */
    snprintf(err, err_sz, "shell has no %s to replace", ICON_PATH);
    goto fail;
  }
  if (!have_spec) {
    if (n >= cap) {
      snprintf(err, err_sz, "too many entries");
      goto fail;
    }
    owner_take(list, owned_name, &n, SPEC_PATH);
    list[n].data = own_bytes(owned_data + n, (const unsigned char *)spec_json,
                             spec_n);
    list[n].len = spec_n;
    list[n].deflate = 1;
    if (!list[n].data) {
      n++;
      snprintf(err, err_sz, "out of memory");
      goto fail;
    }
    n++;
  }

  free(owned_name);
  free(owned_data);
  *ents = list;
  return n;

fail:
  for (int i = 0; i < n; i++) {
    free(owned_name[i]);
    free(owned_data[i]);
  }
  free(list);
  free(owned_name);
  free(owned_data);
  return -1;
}

void cst_forge_entries_free(cst_zip_new_ent_t *ents, int n) {
  if (!ents) return;
  for (int i = 0; i < n; i++) {
    free((void *)ents[i].name);
    free((void *)ents[i].data);
  }
  free(ents);
}

/* ── build ──────────────────────────────────────────────────────────── */

int cst_forge_build(cst_forge_store_t *st, const unsigned char *shell,
                    size_t shell_n, const cst_forge_spec_t *spec,
                    const cst_rsa_key_t *key, cst_forge_result_t *res,
                    char *err, size_t err_sz) {
  char dummy[256];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!st || !shell || !shell_n || !spec || !spec->id[0] || !key || !res) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  memset(res, 0, sizeof(*res));
  err[0] = 0;

  char pkg[128];
  if (cst_forge_package_for(spec->id, pkg) != 0) {
    snprintf(err, err_sz, "cannot derive a package name");
    return -1;
  }
  snprintf(res->package, sizeof(res->package), "%s", pkg);
  snprintf(res->label, sizeof(res->label), "%s", spec->label);
  res->version_code = spec->version_code;

  /* The archive address is a function of every input that shapes it. */
  cst_fbuf_t id;
  cst_fbuf_init(&id);
  cst_fbuf_puts(&id, "forge-v1\n");
  cst_fbuf_put(&id, shell, shell_n);
  cst_fbuf_u32le(&id, (uint32_t)shell_n);
  cst_fbuf_puts(&id, spec->spec_json ? spec->spec_json : "");
  cst_fbuf_puts(&id, pkg);
  cst_fbuf_puts(&id, spec->label);
  cst_fbuf_u32le(&id, (uint32_t)spec->version_code);
  cst_fbuf_put(&id, key->n, CST_FORGE_RSA_BYTES);

  cst_zip_t z;
  if (cst_forge_zip_open(&z, shell, shell_n) != 0) {
    cst_fbuf_free(&id);
    snprintf(err, err_sz, "shell is not a readable APK");
    return -1;
  }
  res->from_shell_slot = 0;

  const cst_zip_ent_t *man = cst_forge_zip_find(&z, "AndroidManifest.xml");
  if (!man) {
    cst_forge_zip_close(&z);
    cst_fbuf_free(&id);
    snprintf(err, err_sz, "shell has no AndroidManifest.xml");
    return -1;
  }
  cst_fbuf_t manbuf;
  char rerr[160];
  if (cst_forge_zip_read(&z, man, &manbuf, rerr, sizeof(rerr)) != 0) {
    cst_forge_zip_close(&z);
    cst_fbuf_free(&id);
    snprintf(err, err_sz, "manifest: %s", rerr);
    return -1;
  }
  cst_fbuf_t icon;
  cst_fbuf_init(&icon);
  if (cst_forge_icon_png(&icon, spec->id, 192) != 0) {
    cst_fbuf_free(&manbuf);
    cst_fbuf_free(&id);
    cst_forge_zip_close(&z);
    snprintf(err, err_sz, "cannot render the icon");
    return -1;
  }
  cst_fbuf_u32le(&id, (uint32_t)manbuf.len);
  cst_fbuf_put(&id, manbuf.p, manbuf.len);
  cst_fbuf_put(&id, icon.p, icon.len);

  char out_hex[65];
  cst_forge_sha256_hex(id.p, id.len, out_hex);
  cst_fbuf_free(&id);
  snprintf(res->out_hex, sizeof(res->out_hex), "%s", out_hex);

  char outdir[1200], apk_path[1300];
  if (cst_forge_store_out(st, out_hex, outdir, sizeof(outdir)) != 0) {
    cst_fbuf_free(&manbuf);
    cst_fbuf_free(&icon);
    cst_forge_zip_close(&z);
    snprintf(err, err_sz, "cannot create the output directory");
    return -1;
  }
  int k = snprintf(apk_path, sizeof(apk_path), "%s/app.apk", outdir);
  if (k < 0 || (size_t)k >= sizeof(apk_path)) {
    cst_fbuf_free(&manbuf);
    cst_fbuf_free(&icon);
    cst_forge_zip_close(&z);
    snprintf(err, err_sz, "output path too long");
    return -1;
  }

  /* Already built: the store is the answer, and the signer stays cold. */
  FILE *probe = fopen(apk_path, "rb");
  if (probe) {
    fseek(probe, 0, SEEK_END);
    long size = ftell(probe);
    fclose(probe);
    if (size > 0) {
      res->cached = 1;
      res->apk_bytes = size;
      snprintf(res->apk_path, sizeof(res->apk_path), "%.1199s", apk_path);
      cst_fbuf_free(&manbuf);
      cst_fbuf_free(&icon);
      cst_forge_zip_close(&z);
      return 0;
    }
  }

  /* 5. manifest: rename in place, keeping every offset. */
  if (cst_forge_axml_patch(manbuf.p, manbuf.len, pkg, spec->label,
                           spec->version_code, err, err_sz) != 0) {
    cst_fbuf_free(&manbuf);
    cst_fbuf_free(&icon);
    cst_forge_zip_close(&z);
    return -1;
  }

  /* 7. everything but the manifest, the icon and the spec. */
  cst_zip_new_ent_t *ents = NULL;
  int n = cst_forge_entries_for(&z, manbuf.p, manbuf.len, icon.p, icon.len,
                                spec->spec_json ? spec->spec_json : "{}", &ents,
                                err, err_sz);
  cst_fbuf_free(&manbuf);
  cst_fbuf_free(&icon);
  cst_forge_zip_close(&z);
  if (n < 0) return -1;

  /* 8. sign. */
  cst_fbuf_t apk;
  cst_fbuf_init(&apk);
  int rc = cst_forge_apk_v2_sign(&apk, ents, n, key, err, err_sz);
  cst_forge_entries_free(ents, n);
  if (rc != 0) {
    cst_fbuf_free(&apk);
    return -1;
  }

  /* 9. store: write the APK, then the spec beside it, then the record. */
  FILE *f = fopen(apk_path, "wb");
  if (!f) {
    cst_fbuf_free(&apk);
    snprintf(err, err_sz, "cannot write %s", apk_path);
    return -1;
  }
  size_t put = fwrite(apk.p, 1, apk.len, f);
  int bad = ferror(f);
  if (fclose(f) != 0 || bad || put != apk.len) {
    cst_fbuf_free(&apk);
    snprintf(err, err_sz, "short write on %s", apk_path);
    return -1;
  }
  res->apk_bytes = (long)apk.len;

  char spec_path[1300];
  snprintf(spec_path, sizeof(spec_path), "%s/spec.json", outdir);
  f = fopen(spec_path, "wb");
  if (f) {
    const char *sj = spec->spec_json ? spec->spec_json : "{}";
    fwrite(sj, 1, strlen(sj), f);
    fclose(f);
  }

  /* meta.json is what `hermit --forge-list`, the TUI and /api/forge read to
   * describe the app without opening the APK or re-parsing the spec. */
  char meta_path[1300];
  snprintf(meta_path, sizeof(meta_path), "%s/meta.json", outdir);
  f = fopen(meta_path, "wb");
  if (f) {
    fprintf(f,
            "{\"id\":\"%s\",\"package\":\"%s\",\"label\":\"%s\","
            "\"versionCode\":%d,\"bytes\":%ld,\"sha256\":\"%s\"}\n",
            spec->id, pkg, spec->label, spec->version_code, res->apk_bytes,
            out_hex);
    fclose(f);
  }

  /* The derivation record: what went in and what came out, so `drv/<sha>` is
   * a self-contained answer to "how was this built". */
  char shell_hex[65];
  cst_forge_sha256_hex(shell, shell_n, shell_hex);
  char recipe[1600];
  k = snprintf(recipe, sizeof(recipe),
               "{\"kind\":\"forge-app\",\"id\":\"%s\",\"package\":\"%s\","
               "\"versionCode\":%d,\"apk\":\"%s\",\"bytes\":%ld,"
               "\"shell_sha256\":\"%s\",\"signer\":\"cst-forge\"}",
               spec->id, pkg, spec->version_code, out_hex, res->apk_bytes,
               shell_hex);
  if (k > 0 && (size_t)k < sizeof(recipe)) {
    char drv_hex[65];
    char rerr2[160];
    cst_forge_store_drv(st, recipe, drv_hex, rerr2, sizeof(rerr2));
  }

  snprintf(res->apk_path, sizeof(res->apk_path), "%.1199s", apk_path);
  cst_fbuf_free(&apk);
  return 0;
}
