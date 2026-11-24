/* Hermit forge — the on-device native micro-app forging engine.
 *
 * A forged app is a real, independently installable Android APK: its own
 * package name, its own launcher label and icon, its own signature. Nothing
 * about it is a web sandbox — the shell it is grafted onto is a native
 * Activity whose UI is drawn by a declarative DSL renderer, and the agent's
 * generated work is injected as a content-addressed asset that the renderer
 * evaluates at runtime.
 *
 * The four layers, bottom-up:
 *
 *   cst_forge_zip_*     a deterministic ZIP reader/writer (fixed timestamps,
 *                       fixed order, stored or deflated entries)
 *   cst_forge_axml_*    in-place surgery on compiled AndroidManifest.xml:
 *                       the package/label slots are fixed-length, so a rename
 *                       never moves a byte of the string pool
 *   cst_forge_rsa_*     RSA-2048 key generation, PKCS#1 v1.5, a self-signed
 *                       X.509 certificate, and the APK Signature Scheme v2
 *                       block — everything `apksigner verify` checks
 *   cst_forge_store_*   the content-addressed Nix-style store: immutable
 *                       blobs, derivation records, outputs, gc roots, A/B
 *                       slots and an atomically swapped state.json
 *
 * The orchestrator (cst_forge_build) composes those: spec -> dex/asset ->
 * shell -> renamed manifest -> new icon -> signed APK -> store path.
 */
#ifndef CST_FORGE_H
#define CST_FORGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── growable byte buffer ───────────────────────────────────────────── */

typedef struct {
  unsigned char *p;
  size_t len;
  size_t cap;
} cst_fbuf_t;

void cst_fbuf_init(cst_fbuf_t *b);
void cst_fbuf_free(cst_fbuf_t *b);
int cst_fbuf_reserve(cst_fbuf_t *b, size_t extra);
int cst_fbuf_put(cst_fbuf_t *b, const void *data, size_t n);
int cst_fbuf_puts(cst_fbuf_t *b, const char *s);
int cst_fbuf_printf(cst_fbuf_t *b, const char *fmt, ...);
int cst_fbuf_u8(cst_fbuf_t *b, unsigned v);
int cst_fbuf_u16le(cst_fbuf_t *b, unsigned v);
int cst_fbuf_u32le(cst_fbuf_t *b, uint32_t v);
int cst_fbuf_u64le(cst_fbuf_t *b, uint64_t v);
int cst_fbuf_patch_u32le(cst_fbuf_t *b, size_t at, uint32_t v);
int cst_fbuf_patch_u64le(cst_fbuf_t *b, size_t at, uint64_t v);
/* Detach the bytes (caller frees) and reset the buffer. */
unsigned char *cst_fbuf_steal(cst_fbuf_t *b, size_t *len_out);

/* ── hashing ────────────────────────────────────────────────────────── */

/* SHA-256 in one shot and streaming; the store is keyed by its hex form. */
void cst_forge_sha256(const void *data, size_t n, unsigned char out[32]);
void cst_forge_sha256_hex(const void *data, size_t n, char out[65]);

typedef struct {
  uint32_t h[8];
  uint64_t bits;
  unsigned char buf[64];
  size_t n;
} cst_forge_sha256_ctx;

void cst_forge_sha256_init(cst_forge_sha256_ctx *c);
void cst_forge_sha256_update(cst_forge_sha256_ctx *c, const void *data, size_t n);
void cst_forge_sha256_final(cst_forge_sha256_ctx *c, unsigned char out[32]);

/* CRC-32 (ZIP) and Adler-32 (zlib streams), as the container formats need. */
uint32_t cst_forge_crc32(uint32_t crc, const void *data, size_t n);
uint32_t cst_forge_adler32(uint32_t adler, const void *data, size_t n);

/* ── ZIP ────────────────────────────────────────────────────────────── */

typedef struct {
  char name[256];        /* entry path inside the archive */
  uint32_t crc;
  uint32_t size;         /* uncompressed */
  uint32_t packed;       /* stored size */
  uint16_t method;       /* 0 = stored, 8 = deflate */
  uint32_t hdr_off;      /* local header offset in the file */
  uint32_t data_off;     /* payload offset in the file */
} cst_zip_ent_t;

typedef struct {
  unsigned char *data;   /* the whole archive, owned */
  size_t len;
  cst_zip_ent_t *ent;
  int n;
  uint32_t cd_off;       /* central directory start */
} cst_zip_t;

/** Parse an archive. 0 on success; -1 on a malformed file (a forged shell is
 *  always read back through this before it is signed, so the parser is the
 *  first gate against a broken template). */
int cst_forge_zip_open(cst_zip_t *z, const void *data, size_t n);
void cst_forge_zip_close(cst_zip_t *z);
const cst_zip_ent_t *cst_forge_zip_find(const cst_zip_t *z, const char *name);
/* Payload bytes of an entry (NULL when missing). */
const unsigned char *cst_forge_zip_data(const cst_zip_t *z, const cst_zip_ent_t *e);

/** The entry's uncompressed contents, inflated when the entry is deflated.
 *  `out` is reset and filled; the caller frees it. */
int cst_forge_zip_read(const cst_zip_t *z, const cst_zip_ent_t *e, cst_fbuf_t *out,
                       char *err, size_t err_sz);

/** One entry destined for a new archive. `data` is copied by the writer. */
typedef struct {
  const char *name;
  const unsigned char *data;
  size_t len;
  int deflate;   /* ask for deflate; the writer falls back to stored when the
                  * compressed form would be larger (as zip does) */
} cst_zip_new_ent_t;

/** Write a deterministic archive: every entry gets the fixed 1980-01-01
 *  timestamp, entries are emitted in the order given, and no extra field is
 *  written. The same inputs therefore always produce the same bytes — which
 *  is what lets the store address an APK by its hash. */
int cst_forge_zip_write(cst_fbuf_t *out, const cst_zip_new_ent_t *ents, int n,
                        char *err, size_t err_sz);

/* ── compiled AndroidManifest.xml (AXML) ────────────────────────────── */

/* The shell is built with fixed-length placeholder slots so a rename is a
 * pure byte substitution: nothing moves, no offset table is rewritten, and
 * the result is byte-identical in size (which the in-place signing path
 * relies on). */
#define CST_FORGE_PKG_SLOT 48   /* bytes reserved for the package name */
#define CST_FORGE_LABEL_SLOT 32 /* bytes reserved for android:label */

typedef struct {
  char package[128];      /* read out of the pool */
  char label[128];
  int32_t version_code;
  int32_t min_sdk;
  int32_t target_sdk;
} cst_axml_info_t;

/** Read the package/label/versionCode out of a compiled manifest. */
int cst_forge_axml_info(const void *xml, size_t n, cst_axml_info_t *out);

/** How many UTF-16 units `s` costs, or (size_t)-1 when it is not valid UTF-8.
 *  A manifest slot is sized in units, not bytes — "计算器" is nine bytes but
 *  three units — so the label and the package name are measured this way
 *  before they are written. */
size_t cst_forge_utf16_units(const char *s);

/** Rename the package and label in place. `pkg` and `label` must be shorter
 *  than the reserved slots; leftover bytes are NUL-padded. `version_code` < 0
 *  leaves it alone. Returns 0, or -1 with a reason. */
int cst_forge_axml_patch(unsigned char *xml, size_t n, const char *pkg,
                         const char *label, int32_t version_code,
                         char *err, size_t err_sz);

/* ── PNG (launcher icon) ────────────────────────────────────────────── */

/** Write an RGBA PNG. The icon is generated from the app's own id so the two
 *  apps forged from the same shell never look alike. Stored deflate blocks
 *  keep this dependency-free (no zlib on the device). */
int cst_forge_png_rgba(cst_fbuf_t *out, int w, int h,
                       const unsigned char *rgba, char *err, size_t err_sz);

/* A deterministic launcher icon for `seed`: a saturated disc with a
 * pronounced glyph cut out of the middle, on a dark rounded square. */
int cst_forge_icon_png(cst_fbuf_t *out, const char *seed, int size);

/* ── RSA / X.509 / APK v2 ───────────────────────────────────────────── */

/* A 2048-bit key is always 256 bytes of modulus, so every structure below
 * has a fixed size. */
#define CST_FORGE_RSA_BYTES 256

typedef struct {
  unsigned char n[CST_FORGE_RSA_BYTES]; /* big-endian modulus */
  unsigned char e[CST_FORGE_RSA_BYTES]; /* big-endian public exponent */
  unsigned char d[CST_FORGE_RSA_BYTES]; /* big-endian private exponent */
  unsigned char p[CST_FORGE_RSA_BYTES / 2];
  unsigned char q[CST_FORGE_RSA_BYTES / 2];
  unsigned char dp[CST_FORGE_RSA_BYTES / 2];
  unsigned char dq[CST_FORGE_RSA_BYTES / 2];
  unsigned char qinv[CST_FORGE_RSA_BYTES / 2];
} cst_rsa_key_t;

/** Generate a key. `seed` drives the deterministic RNG so the same seed
 *  yields the same key (the store depends on reproducibility); pass NULL for
 *  a random one. This is slow-ish (~a few hundred ms) but runs once. */
int cst_forge_rsa_generate(cst_rsa_key_t *k, const void *seed, size_t seed_n,
                           char *err, size_t err_sz);

/** Raw RSA (no padding) primitives, exposed because the tests check them. */
int cst_forge_rsa_public(const cst_rsa_key_t *k, const unsigned char *in,
                         unsigned char out[CST_FORGE_RSA_BYTES]);
int cst_forge_rsa_private(const cst_rsa_key_t *k, const unsigned char *in,
                          unsigned char out[CST_FORGE_RSA_BYTES]);

/** RSASSA-PKCS1-v1_5 with SHA-256 (the APK v2 algorithm 0x0103). */
int cst_forge_rsa_sign_sha256(const cst_rsa_key_t *k, const void *msg,
                              size_t n, unsigned char out[CST_FORGE_RSA_BYTES]);

/** SubjectPublicKeyInfo DER for the key (what goes in the v2 signer block). */
int cst_forge_rsa_spki(const cst_rsa_key_t *k, cst_fbuf_t *out);

/** A self-signed X.509 certificate over that key. The serial and validity are
 *  derived from the key, so the certificate is reproducible. */
int cst_forge_rsa_cert(const cst_rsa_key_t *k, cst_fbuf_t *out);

/** Append an APK Signature Scheme v2 block and the central directory for the
 *  entries written in `body` (the local headers + payloads). `apk` receives
 *  the finished archive. This is the step `apksigner verify` signs off on. */
int cst_forge_apk_v2_sign(cst_fbuf_t *apk, const cst_zip_new_ent_t *ents,
                          int n, const cst_rsa_key_t *k, char *err,
                          size_t err_sz);

/** Where the signing key lives: the store's keys/ dir, generated on first use
 *  and reloaded from a PEM-ish fixed-layout file after that. */
int cst_forge_key_load_or_create(const char *forge_root, cst_rsa_key_t *k,
                                 char *err, size_t err_sz);

/* ── content-addressed store ────────────────────────────────────────── */

/* Layout under the forge root:
 *
 *   blobs/<sha256>          immutable file contents (shell, spec, dex, icon)
 *   drv/<sha256>.json       a derivation: inputs + recipe + what it claims
 *   out/<sha256>/           a realised app (its apk, manifest info, spec)
 *   gc_roots/<name>         a symlink-ish text file naming a live out/ path
 *   slots/slot_a, slot_b    the A/B payload slots, read-only
 *   state.json              the atomic pointer: {active, generation, ...}
 *   keys/                   the signer
 */
typedef struct {
  char root[1024];
} cst_forge_store_t;

int cst_forge_store_open(cst_forge_store_t *s, const char *root, char *err,
                         size_t err_sz);
/** Write immutable bytes, return their hex digest (store path segment). */
int cst_forge_store_put(cst_forge_store_t *s, const void *data, size_t n,
                        char hex[65], char *err, size_t err_sz);
int cst_forge_store_has(const cst_forge_store_t *s, const char *hex);
/** Read a blob into memory (malloc'd, caller frees). */
int cst_forge_store_get(const cst_forge_store_t *s, const char *hex,
                        unsigned char **out, size_t *n);
/** The absolute path of a blob. */
int cst_forge_store_blob_path(const cst_forge_store_t *s, const char *hex,
                              char *out, size_t out_sz);
/** Record a derivation (the recipe JSON text) under its own digest. */
int cst_forge_store_drv(cst_forge_store_t *s, const char *recipe_json,
                        char hex[65], char *err, size_t err_sz);
/** Materialise an output directory and return its path. */
int cst_forge_store_out(cst_forge_store_t *s, const char *hex, char *out,
                        size_t out_sz);
/** Pin an output so gc keeps it. */
int cst_forge_store_root(cst_forge_store_t *s, const char *name,
                         const char *hex, char *err, size_t err_sz);
/** Delete one realised app (out/<hex> and its drv record). A pinned output
 *  is refused rather than silently un-pinned: the pin says something outside
 *  the store still refers to it. */
int cst_forge_store_remove(cst_forge_store_t *s, const char *hex, char *err,
                           size_t err_sz);
/** Drop unreferenced outputs; returns how many were removed. `keep_hex` (may
 *  be NULL) survives even without a root. */
int cst_forge_store_gc(cst_forge_store_t *s, const char *keep_hex);

/* A/B slots: the running app's own dex lives in exactly one of them, and
 * state.json says which. Switching is a rename, never a half-written file. */
typedef struct {
  int active;         /* 0 = slot_a, 1 = slot_b */
  int generation;
  char slot[65];      /* digest of what is in the active slot */
  char rolled_back;   /* 1 when the watchdog last fired */
  int crash_count;
  char last_error[512];
} cst_forge_state_t;

int cst_forge_state_read(const char *forge_root, cst_forge_state_t *st);
int cst_forge_state_write(const char *forge_root, const cst_forge_state_t *st,
                          char *err, size_t err_sz);
/** Stage bytes into the inactive slot and switch state.json to it. Returns
 *  the slot index that is now active. */
int cst_forge_slot_commit(const char *forge_root, const void *data, size_t n,
                          char hex[65], char *err, size_t err_sz);
/** Swap back to the other slot (the watchdog's action). */
int cst_forge_slot_rollback(const char *forge_root, const char *why, char *err,
                            size_t err_sz);
/** Read the active slot's bytes (malloc'd). */
int cst_forge_slot_read(const char *forge_root, unsigned char **out, size_t *n);

/* ── the orchestrator ───────────────────────────────────────────────── */

/* A spec is what the agent writes: one JSON object. Everything the app is,
 * including the UI tree, lives here; the shell is only a renderer. */
typedef struct {
  char id[64];          /* 1..47 chars of [a-z0-9-], the forge name */
  char label[64];       /* launcher label, 1..31 chars */
  int version_code;
  char *spec_json;      /* the whole spec, kept verbatim in the apk */
  int frozen;           /* 1 = a split-off app, 0 = the mother's own hot patch */
} cst_forge_spec_t;

typedef struct {
  char apk_path[1200];
  char out_hex[65];
  char package[128];
  char label[128];
  int version_code;
  long apk_bytes;
  int cached;             /* 1 when the store already had it */
  int from_shell_slot;    /* 0 when the shell template came from disk */
} cst_forge_result_t;

/** Derive the package name from the app id. Fixed width, so the manifest
 *  slot never changes size: xyz.whcself.hermit. + 24 hex-ish chars. */
int cst_forge_package_for(const char *id, char out[128]);

/** Forge one app. `shell` is the base.apk template (its bytes), `spec` the
 *  JSON above. On success the APK is in the store and *res describes it. */
int cst_forge_build(cst_forge_store_t *st, const unsigned char *shell,
                    size_t shell_n, const cst_forge_spec_t *spec,
                    const cst_rsa_key_t *key, cst_forge_result_t *res,
                    char *err, size_t err_sz);

/** Parse and validate a spec's JSON. Returns 0 and fills *out (out->spec_json
 *  is malloc'd). */
int cst_forge_spec_parse(const char *json, size_t n, cst_forge_spec_t *out,
                         char *err, size_t err_sz);
void cst_forge_spec_free(cst_forge_spec_t *s);

/** Build the file list for a forged archive from the shell: every entry is
 *  copied except the ones the forge replaces (manifest, icon, spec asset).
 *  Returns the count, or -1. The caller frees *ents and each `data`. */
int cst_forge_entries_for(cst_zip_t *shell, const unsigned char *manifest,
                          size_t manifest_n, const unsigned char *icon,
                          size_t icon_n, const char *spec_json,
                          cst_zip_new_ent_t **ents, char *err, size_t err_sz);
void cst_forge_entries_free(cst_zip_new_ent_t *ents, int n);

/* ── entry points ───────────────────────────────────────────────────── */

/** `hermit --forge`: read the shell and the spec from disk, forge, print the
 *  result (JSON when `json_out`), optionally `adb install` it. Returns 0 on
 *  success. */
int cst_forge_cli(const char *shell_path, const char *spec_path,
                  const char *root, int install, const char *install_serial,
                  int json_out);

/** Where an "install" goes when the engine does not own the device.
 *
 *  On a desktop the answer is `adb`, run as a child process. Inside the
 *  Android app there is no adb — the engine *is* the app — so the host
 *  registers the one thing that can install there: an Intent handed to the
 *  system installer. Returning 0 means "taken", anything else is a failure
 *  reported to whoever asked. */
typedef int (*cst_forge_installer_t)(const char *apk_path, const char *serial,
                                     void *ud);

/** Install through `fn` instead of spawning adb. `fn` must stay valid for
 *  the life of the process (the app registers one that never changes). */
void cst_forge_set_installer(cst_forge_installer_t fn, void *ud);

/** Whether installs go through the host's installer (see above) rather than
 *  a child process. The UI says "confirm it in the system installer" when
 *  true, because the download has only been handed over at that point. */
int cst_forge_install_is_host(void);

/** One forged APK, installed: `adb install -r -d` on a desktop, the
 *  system installer on Android. 0 when it was installed or handed over. */
int cst_forge_cli_install(const char *apk_path, const char *serial);

/** Where the store lives when nobody said: HERMIT_FORGE_ROOT, else
 *  ~/.hermit/forge. One store per user, so a signing key is reused and a
 *  forged app keeps updating in place instead of colliding with itself. */
const char *cst_forge_default_root(char *out, size_t out_sz);

/** The same build from a spec already in memory: what the HTTP endpoint and
 *  the TUI command call. `spec_json` need not be NUL-terminated. */
int cst_forge_build_text(const char *shell_path, const char *spec_json,
                         size_t spec_n, const char *root,
                         cst_forge_result_t *res, char *err, size_t err_sz);

/** Where the shell template is when nobody said: HERMIT_FORGE_SHELL, then
 *  forge-shell-{arm64-v8a,x86_64}.apk next to the binary and in ../dist.
 *  Returns `out`, or NULL when no template is installed. */
const char *cst_forge_default_shell(char *out, size_t out_sz);

/** One forged app, as the store lists it. */
typedef struct {
  char out_hex[65];    /* the store address, also the /api/forge/apk key */
  char apk_path[1300]; /* store root + out/<hex>/app.apk */
  char id[64];
  char label[64];
  int version_code;
  long bytes;
} cst_forge_app_t;

/** Every realised app under `root/out`, newest first. Returns the count, or
 *  -1 when the root cannot be listed. */
int cst_forge_list(const char *root, cst_forge_app_t *out, int max);

#ifdef __cplusplus
}
#endif
#endif /* CST_FORGE_H */
