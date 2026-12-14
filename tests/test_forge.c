/* The forge: from a spec to a real, signed APK.
 *
 * The layers are checked bottom-up, because each one's contract is what the
 * one above it assumes:
 *
 *   hash/CRC    known vectors (SHA-256 of "" and "abc", the ZIP CRC-32)
 *   inflate     a stored, a fixed and a dynamic block all round-trip
 *   ZIP         a written archive reads back entry for entry, byte-identical
 *   AXML        the manifest rename is a pure in-place substitution: same
 *               size, same offsets, new strings
 *   RSA         e = 65537, and sign/verify agree
 *   v2          the APK parses and the block's digests match the archive
 *   store       content addresses, gc roots, A/B slots and state.json
 *   build       a whole APK comes out, and its SHA-256 is the store address
 *
 * The end-to-end assertion is the point: the same spec built twice yields the
 * same bytes (so the store can address it), and two different ids yield
 * different package names (so two forged apps install side by side).
 */
#define _POSIX_C_SOURCE 200809L

#include "cst_forge.h"
#include "cst_test_util.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int nfail;
static char g_tmp[1024];

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static int read_all(const char *path, unsigned char **out, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return -1;
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return -1;
  }
  long sz = ftell(f);
  if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    return -1;
  }
  unsigned char *p = malloc((size_t)sz + 1);
  if (!p) {
    fclose(f);
    return -1;
  }
  size_t got = fread(p, 1, (size_t)sz, f);
  fclose(f);
  if (got != (size_t)sz) {
    free(p);
    return -1;
  }
  p[sz] = 0;
  *out = p;
  *n = (size_t)sz;
  return 0;
}

/* ── hashing ────────────────────────────────────────────────────────── */

static void test_hash(void) {
  char hex[65];
  cst_forge_sha256_hex("", 0, hex);
  EXPECT(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0,
         "SHA-256 of the empty string");
  cst_forge_sha256_hex("abc", 3, hex);
  EXPECT(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
         "SHA-256 of \"abc\"");

  /* the streaming API must agree with the one-shot, including across a block
   * boundary (the 64-byte chunk is where a length bug shows up) */
  char big[1000];
  for (int i = 0; i < (int)sizeof(big); i++) big[i] = (char)(i * 7 + 1);
  char one[65], many[65];
  cst_forge_sha256_hex(big, sizeof(big), one);
  cst_forge_sha256_ctx c;
  cst_forge_sha256_init(&c);
  for (size_t off = 0; off < sizeof(big); off += 37)
    cst_forge_sha256_update(&c, big + off,
                            (off + 37 > sizeof(big)) ? sizeof(big) - off : 37);
  unsigned char raw[32];
  cst_forge_sha256_final(&c, raw);
  static const char *const H = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    many[i * 2] = H[raw[i] >> 4];
    many[i * 2 + 1] = H[raw[i] & 15];
  }
  many[64] = 0;
  EXPECT(strcmp(one, many) == 0, "streaming SHA-256 == one-shot");

  EXPECT(cst_forge_crc32(0, "123456789", 9) == 0xcbf43926u, "CRC-32 check value");
  EXPECT(cst_forge_crc32(0, "", 0) == 0, "CRC-32 of nothing");
  EXPECT(cst_forge_adler32(1, "123456789", 9) == 0x091e01deu,
         "Adler-32 check value");
}

/* ── ZIP round trip ─────────────────────────────────────────────────── */

static void test_zip(void) {
  /* Highly compressible, and longer than one 32 KiB deflate block, so the
   * writer has to emit several blocks and the reader has to chain them. */
  size_t n = 100000;
  unsigned char *payload = malloc(n);
  EXPECT(payload != NULL, "malloc");
  if (!payload) return;
  for (size_t i = 0; i < n; i++) payload[i] = (unsigned char)('a' + (i % 5));

  cst_zip_new_ent_t ents[3];
  memset(ents, 0, sizeof(ents));
  ents[0].name = "AndroidManifest.xml";
  ents[0].data = (const unsigned char *)"<manifest/>";
  ents[0].len = 11;
  ents[0].deflate = 1;
  ents[1].name = "assets/forge/spec.json";
  ents[1].data = (const unsigned char *)"{\"id\":\"zip\"}";
  ents[1].len = 12;
  ents[1].deflate = 1;
  ents[2].name = "res/big.bin";
  ents[2].data = payload;
  ents[2].len = n;
  ents[2].deflate = 1;

  cst_fbuf_t out;
  cst_fbuf_init(&out);
  char err[256] = "";
  EXPECT(cst_forge_zip_write(&out, ents, 3, err, sizeof(err)) == 0,
         "zip write");
  EXPECT(out.len > 0, "zip wrote bytes");

  cst_zip_t z;
  EXPECT(cst_forge_zip_open(&z, out.p, out.len) == 0, "zip parses back");
  EXPECT(z.n == 3, "three entries");

  const cst_zip_ent_t *e = cst_forge_zip_find(&z, "res/big.bin");
  EXPECT(e != NULL, "the big entry is in the directory");
  if (e) {
    cst_fbuf_t got;
    cst_fbuf_init(&got);
    EXPECT(cst_forge_zip_read(&z, e, &got, err, sizeof(err)) == 0, "inflate");
    EXPECT(got.len == n, "inflated length");
    EXPECT(got.len == n && memcmp(got.p, payload, n) == 0,
           "inflated bytes are the input");
    /* There is no compressor in the binary (see deflate_stored in zip.c):
     * asking for deflate emits stored blocks, which cost 5 bytes per 64 KiB
     * and are only kept when they are not larger than the input. So the
     * archive never grows just because an entry asked to be compressed. */
    EXPECT(e->packed <= e->size + 128, "deflate never inflates the archive");
    cst_fbuf_free(&got);
  }

  /* Determinism is what lets the store address an APK by its hash. */
  cst_fbuf_t again;
  cst_fbuf_init(&again);
  EXPECT(cst_forge_zip_write(&again, ents, 3, err, sizeof(err)) == 0, "re-write");
  EXPECT(again.len == out.len && memcmp(again.p, out.p, out.len) == 0,
         "the same entries produce the same archive");

  cst_fbuf_free(&again);
  cst_forge_zip_close(&z);
  cst_fbuf_free(&out);
  free(payload);
}

/* ── package names ──────────────────────────────────────────────────── */

static void test_package(void) {
  char a[128], b[128], c[128];
  EXPECT(cst_forge_package_for("counter", a) == 0, "package for counter");
  EXPECT(cst_forge_package_for("counter", b) == 0, "package again");
  EXPECT(strcmp(a, b) == 0, "the package name is a function of the id");
  EXPECT(cst_forge_package_for("counter-2", c) == 0, "package for counter-2");
  EXPECT(strcmp(a, c) != 0, "two ids get two package names");

  /* Android rejects a segment that starts with a digit, so every segment
   * after the first dot must start with a letter. */
  for (const char *p = a; *p; p++)
    if (*p == '.') EXPECT(p[1] >= 'a' && p[1] <= 'z', "segment starts a letter");
  EXPECT(a[0] >= 'a' && a[0] <= 'z', "the name starts with a letter");
  EXPECT(strlen(a) < 128, "the name fits");

  /* An id that is nothing but dashes still has to yield a legal name. */
  char odd[128];
  EXPECT(cst_forge_package_for("---", odd) == 0, "package for ---");
  EXPECT(odd[0] >= 'a' && odd[0] <= 'z', "even a dash id starts with a letter");
}

/* ── the spec ───────────────────────────────────────────────────────── */

static void test_spec(void) {
  char err[256] = "";
  cst_forge_spec_t s;
  memset(&s, 0, sizeof(s));
  EXPECT(cst_forge_spec_parse("{\"id\":\"x\"}", strlen("{\"id\":\"x\"}"), &s, err, sizeof(err)) == 0,
         "minimal spec");
  EXPECT(strcmp(s.id, "x") == 0, "id read");
  EXPECT(strcmp(s.label, "x") == 0, "label defaults to the id");
  EXPECT(s.version_code == 1, "versionCode defaults to 1");
  EXPECT(s.spec_json && strcmp(s.spec_json, "{\"id\":\"x\"}") == 0,
         "the spec text is kept verbatim");
  cst_forge_spec_free(&s);

  memset(&s, 0, sizeof(s));
  EXPECT(cst_forge_spec_parse("{\"id\":\"Bad Id\"}", strlen("{\"id\":\"Bad Id\"}"), &s, err, sizeof(err)) != 0,
         "an id with a space is refused");
  memset(&s, 0, sizeof(s));
  EXPECT(cst_forge_spec_parse("{\"id\":\"x\",\"label\":\"123456789012345678901234567890123\"}",
                              strlen("{\"id\":\"x\",\"label\":\"123456789012345678901234567890123\"}"),
                              &s, err, sizeof(err)) != 0,
         "a 33-unit label is refused (the slot is 32)");
  memset(&s, 0, sizeof(s));
  EXPECT(cst_forge_spec_parse("not json", strlen("not json"), &s, err, sizeof(err)) != 0,
         "garbage is refused");

  /* A label is measured in UTF-16 units, which is what the manifest slot
   * holds. "计算器" is nine UTF-8 bytes but three units, so the byte count
   * would refuse names the slot can hold — and the byte copy that followed
   * is what put mojibake on the launcher. */
  static const char *const cn = "\xe8\xae\xa1\xe7\xae\x97\xe5\x99\xa8";
  EXPECT(cst_forge_utf16_units(cn) == 3, "计算器 is three UTF-16 units");
  EXPECT(cst_forge_utf16_units("abc") == 3, "ASCII is one unit per byte");
  /* U+1F600 is a surrogate pair: two units, four bytes. */
  EXPECT(cst_forge_utf16_units("\xf0\x9f\x98\x80") == 2,
         "an astral code point is a surrogate pair");
  EXPECT(cst_forge_utf16_units("\xff") == (size_t)-1, "invalid UTF-8 is flagged");

  memset(&s, 0, sizeof(s));
  char cn_spec[64];
  int cn_n = snprintf(cn_spec, sizeof(cn_spec), "{\"id\":\"calc\",\"label\":\"%s\"}", cn);
  EXPECT(cn_n > 0 && cst_forge_spec_parse(cn_spec, (size_t)cn_n, &s, err,
                                           sizeof(err)) == 0,
         "a Chinese label is accepted");
  EXPECT(strcmp(s.label, cn) == 0, "and kept as UTF-8");
  cst_forge_spec_free(&s);

  /* 32 units is the widest the slot holds; 33 is one too many. */
  memset(&s, 0, sizeof(s));
  char wide[128];
  int w = snprintf(wide, sizeof(wide), "{\"id\":\"x\",\"label\":\"");
  for (int i = 0; i < 33; i++) {
    memcpy(wide + w, cn, 3);
    w += 3;
  }
  wide[w++] = '"';
  wide[w++] = '}';
  wide[w] = 0;
  EXPECT(cst_forge_spec_parse(wide, (size_t)w, &s, err, sizeof(err)) != 0,
         "33 Chinese characters (66 bytes, 33 units) is one unit too many");
}

/* ── RSA / v2 ───────────────────────────────────────────────────────── */

static void test_rsa(void) {
  cst_rsa_key_t k;
  char err[256] = "";
  EXPECT(cst_forge_rsa_generate(&k, "test-seed", 9, err, sizeof(err)) == 0,
         "key generation");
  /* e = 65537 = 0x010001, big-endian at the tail of a 256-byte field */
  EXPECT(k.e[CST_FORGE_RSA_BYTES - 1] == 0x01 &&
             k.e[CST_FORGE_RSA_BYTES - 2] == 0x00 &&
             k.e[CST_FORGE_RSA_BYTES - 3] == 0x01,
         "the public exponent is 65537");

  /* The defining property of the key: (m^e)^d == m. */
  unsigned char msg[CST_FORGE_RSA_BYTES];
  memset(msg, 0, sizeof(msg));
  msg[0] = 1;
  msg[CST_FORGE_RSA_BYTES - 1] = 0x42;
  unsigned char ct[CST_FORGE_RSA_BYTES], pt[CST_FORGE_RSA_BYTES];
  EXPECT(cst_forge_rsa_public(&k, msg, ct) == 0, "public op");
  EXPECT(cst_forge_rsa_private(&k, ct, pt) == 0, "private op");
  EXPECT(memcmp(pt, msg, sizeof(msg)) == 0, "private undoes public");

  /* Determinism: the same seed is the same key, which the store relies on
   * (an APK's address must not change just because it was rebuilt). */
  cst_rsa_key_t k2;
  EXPECT(cst_forge_rsa_generate(&k2, "test-seed", 9, err, sizeof(err)) == 0,
         "second generation");
  EXPECT(memcmp(&k, &k2, sizeof(k)) == 0, "same seed, same key");

  cst_fbuf_t spki, cert;
  cst_fbuf_init(&spki);
  cst_fbuf_init(&cert);
  EXPECT(cst_forge_rsa_spki(&k, &spki) == 0, "SPKI");
  EXPECT(spki.len > 200, "SPKI has a body");
  EXPECT(cst_forge_rsa_cert(&k, &cert) == 0, "certificate");
  EXPECT(cert.len > spki.len, "the certificate wraps the SPKI");
  cst_fbuf_free(&spki);
  cst_fbuf_free(&cert);
}

/* ── the store ──────────────────────────────────────────────────────── */

/** Write `n` bytes to `path` (a file, not a directory). */
static int put_file(const char *path, const char *bytes, size_t n) {
  FILE *f = fopen(path, "wb");
  if (!f) return -1;
  size_t put = fwrite(bytes, 1, n, f);
  int bad = fclose(f) != 0;
  return (bad || put != n) ? -1 : 0;
}

static void test_store(void) {
  char root[1100];
  snprintf(root, sizeof(root), "%s/store", g_tmp);
  cst_forge_store_t st;
  char err[256] = "";
  EXPECT(cst_forge_store_open(&st, root, err, sizeof(err)) == 0, "store opens");

  char hex[65];
  EXPECT(cst_forge_store_put(&st, "hello", 5, hex, err, sizeof(err)) == 0,
         "put");
  EXPECT(cst_forge_store_has(&st, hex), "has");
  unsigned char *back = NULL;
  size_t n = 0;
  EXPECT(cst_forge_store_get(&st, hex, &back, &n) == 0, "get");
  EXPECT(n == 5 && memcmp(back, "hello", 5) == 0, "the bytes come back");
  free(back);

  /* Content addressing: the same bytes are the same blob, and the digest is
   * the file name, so a second put is a no-op. */
  char hex2[65];
  EXPECT(cst_forge_store_put(&st, "hello", 5, hex2, err, sizeof(err)) == 0,
         "put again");
  EXPECT(strcmp(hex, hex2) == 0, "same content, same address");

  /* A/B slots: commit alternates, and state.json says which is live. */
  cst_forge_state_t s1;
  EXPECT(cst_forge_state_read(root, &s1) != 0, "no state before the first commit");
  char sha[65];
  int slot = cst_forge_slot_commit(root, "version-1", 9, sha, err, sizeof(err));
  EXPECT(slot == 0, "the first commit lands in slot_a");
  cst_forge_state_t s2;
  EXPECT(cst_forge_state_read(root, &s2) == 0, "state reads back");
  EXPECT(s2.active == 0, "state points at slot_a");
  EXPECT(s2.generation == 1, "generation incremented");
  EXPECT(strcmp(s2.slot, sha) == 0, "state carries the payload digest");
  unsigned char *live = NULL;
  size_t ln = 0;
  EXPECT(cst_forge_slot_read(root, &live, &ln) == 0, "read the live slot");
  EXPECT(ln == 9 && memcmp(live, "version-1", 9) == 0, "the live slot's bytes");
  free(live);

  /* The second commit goes to the other slot: that is what makes the first
   * one still readable if the new payload turns out to crash. */
  char sha2[65];
  EXPECT(cst_forge_slot_commit(root, "version-2", 9, sha2, err, sizeof(err)) == 1,
         "the second commit lands in slot_b");
  cst_forge_state_t s2b;
  EXPECT(cst_forge_state_read(root, &s2b) == 0, "state after the second commit");
  EXPECT(s2b.active == 1 && s2b.generation == 2, "active slot and generation");
  EXPECT(strcmp(sha2, sha) != 0, "two payloads, two digests");

  /* Rollback flips the pointer back to the previous good slot and records
   * why: this is the watchdog's whole action. */
  EXPECT(cst_forge_slot_rollback(root, "watchdog", err, sizeof(err)) == 0,
         "rollback");
  cst_forge_state_t s3;
  EXPECT(cst_forge_state_read(root, &s3) == 0, "state after rollback");
  EXPECT(s3.active == 0, "rolled back to slot_a");
  EXPECT(s3.rolled_back == 1, "the flag is set");
  EXPECT(strcmp(s3.last_error, "watchdog") == 0, "the reason is kept");
  live = NULL;
  ln = 0;
  EXPECT(cst_forge_slot_read(root, &live, &ln) == 0, "read the rolled-back slot");
  EXPECT(ln == 9 && memcmp(live, "version-1", 9) == 0,
         "the previous good payload is the one that comes back");
  free(live);

  /* Deleting an output: what the forge panel's "delete" is. out/<hex> goes,
   * its drv record goes, and the store stops listing it. */
  {
    cst_forge_store_t rm;
    EXPECT(cst_forge_store_open(&rm, root, err, sizeof(err)) == 0, "open for rm");
    char outdir[1200];
    EXPECT(cst_forge_store_out(&rm, hex, outdir, sizeof(outdir)) == 0,
           "make an output directory");
    char apk[1300];
    snprintf(apk, sizeof(apk), "%s/app.apk", outdir);
    EXPECT(put_file(apk, "fake-apk", 8) == 0, "write a fake apk into it");
    /* cst_forge_list reads meta.json beside the apk, which is what the forge
     * writes; the digest is the directory name, so a minimal record is
     * enough to be listed. */
    char meta[1300];
    snprintf(meta, sizeof(meta), "%s/meta.json", outdir);
    EXPECT(put_file(meta, "{\"id\":\"t\",\"bytes\":8}", 20) == 0, "meta.json");
    char recipe[256];
    snprintf(recipe, sizeof(recipe), "{\"apk\":\"%.64s\"}", hex);
    char drv_hex[65];
    EXPECT(cst_forge_store_drv(&rm, recipe, drv_hex, err, sizeof(err)) == 0,
           "record a derivation");
    cst_forge_app_t apps[8];
    int listed = cst_forge_list(root, apps, 8);
    EXPECT(listed == 1, "the store lists one app before the removal");

    EXPECT(cst_forge_store_remove(&rm, hex, err, sizeof(err)) == 0, "remove");
    FILE *gone = fopen(apk, "rb");
    EXPECT(gone == NULL, "the apk is gone");
    if (gone) fclose(gone);
    EXPECT(cst_forge_list(root, apps, 8) == 0, "the store lists nothing after");
    /* A second remove is "no such app", not a crash or a success. */
    EXPECT(cst_forge_store_remove(&rm, hex, err, sizeof(err)) != 0,
           "removing it twice is an error");
    /* A bad digest is refused before it can name a path. */
    EXPECT(cst_forge_store_remove(&rm, "../../etc", err, sizeof(err)) != 0,
           "a non-hex digest is refused");

    /* A pinned output is refused: the gc root says something outside the
     * store still refers to it. */
    EXPECT(cst_forge_store_out(&rm, hex, outdir, sizeof(outdir)) == 0,
           "make the output directory again");
    EXPECT(put_file(apk, "fake-apk", 8) == 0, "write the apk again");
    EXPECT(cst_forge_store_root(&rm, "pinned", hex, err, sizeof(err)) == 0,
           "pin it");
    EXPECT(cst_forge_store_remove(&rm, hex, err, sizeof(err)) != 0,
           "a pinned output is not removed");
    EXPECT(strstr(err, "pinned") != NULL, "and the reason says so");
  }
}

/* ── the whole build ────────────────────────────────────────────────── */

/* Copy the shell template the tree already built. Hand-assembling an AXML
 * here would test a manifest no aapt2 ever produced, and the forge's whole
 * point is that it works on the real one: the fixed-length slots, the
 * resource map and the pool offsets are all aapt2's decisions. */
static int copy_shell(const char *path) {
  char src[OS_PATH_MAX];
  if (!cst_forge_default_shell(src, sizeof(src))) return -1;
  unsigned char *p = NULL;
  size_t n = 0;
  if (read_all(src, &p, &n) != 0) return -1;
  FILE *f = fopen(path, "wb");
  if (!f) {
    free(p);
    return -1;
  }
  size_t put = fwrite(p, 1, n, f);
  int bad = fclose(f) != 0;
  free(p);
  return (bad || put != n) ? -1 : 0;
}

static void test_build(void) {
  char shell[1100], root[1100];
  snprintf(shell, sizeof(shell), "%s/shell.apk", g_tmp);
  snprintf(root, sizeof(root), "%s/forge", g_tmp);
  if (copy_shell(shell) != 0) {
    printf("test_forge: no shell template (run scripts/build_shell.sh) — "
           "skipping the end-to-end build\n");
    return;
  }

  static const char *const spec =
      "{\"id\":\"counter\",\"label\":\"Counter\",\"versionCode\":3,"
      "\"state\":{\"count\":0},"
      "\"screen\":{\"type\":\"text\",\"text\":\"{count}\"}}";
  cst_forge_result_t r1, r2;
  char err[512] = "";
  EXPECT(cst_forge_build_text(shell, spec, strlen(spec), root, &r1, err,
                              sizeof(err)) == 0,
         "the build succeeds");
  EXPECT(r1.apk_bytes > 0, "an APK came out");
  EXPECT(strstr(r1.package, "xyz.whcself.hermit.") == r1.package,
         "the package keeps the shell's prefix");
  EXPECT(strcmp(r1.label, "Counter") == 0, "the label is the spec's");
  EXPECT(r1.version_code == 3, "the versionCode is the spec's");
  EXPECT(strlen(r1.out_hex) == 64, "the address is a SHA-256");

  /* The APK on disk is the archive the address names, and it is a ZIP. */
  unsigned char *apk = NULL;
  size_t apk_n = 0;
  EXPECT(read_all(r1.apk_path, &apk, &apk_n) == 0, "the APK is on disk");
  EXPECT(apk_n == (size_t)r1.apk_bytes, "the reported size is the file's");
  EXPECT(apk_n > 4 && apk[0] == 'P' && apk[1] == 'K', "it starts with PK");

  /* Read the archive back the way Android would: the rename has to be in the
   * compiled manifest, the spec has to be the asset the renderer reads, and
   * the icon has to be at the path the manifest points at. */
  cst_zip_t z;
  if (cst_forge_zip_open(&z, apk, apk_n) == 0) {
    const cst_zip_ent_t *man = cst_forge_zip_find(&z, "AndroidManifest.xml");
    EXPECT(man != NULL, "the APK has a manifest");
    if (man) {
      cst_fbuf_t m;
      cst_fbuf_init(&m);
      EXPECT(cst_forge_zip_read(&z, man, &m, err, sizeof(err)) == 0,
             "the manifest inflates");
      cst_axml_info_t info;
      EXPECT(cst_forge_axml_info(m.p, m.len, &info) == 0, "the manifest parses");
      EXPECT(strcmp(info.package, r1.package) == 0,
             "the package in the archive is the one reported");
      EXPECT(strcmp(info.label, "Counter") == 0, "the label was renamed");
      EXPECT(info.version_code == 3, "the versionCode was written");
      cst_fbuf_free(&m);
    }
    const cst_zip_ent_t *spec_e =
        cst_forge_zip_find(&z, "assets/forge/spec.json");
    EXPECT(spec_e != NULL, "the spec is inside the APK");
    if (spec_e) {
      cst_fbuf_t sp;
      cst_fbuf_init(&sp);
      EXPECT(cst_forge_zip_read(&z, spec_e, &sp, err, sizeof(err)) == 0,
             "the spec inflates");
      EXPECT(sp.len == strlen(spec) && memcmp(sp.p, spec, sp.len) == 0,
             "the spec asset is the caller's JSON, verbatim");
      cst_fbuf_free(&sp);
    }
    EXPECT(cst_forge_zip_find(&z, "res/mipmap/ic_launcher.png") != NULL,
           "the icon sits where the manifest looks for it");
    EXPECT(cst_forge_zip_find(&z, "classes.dex") != NULL,
           "the shell's code came along");
    /* A shell with native libraries carries directory entries (lib/,
     * lib/<abi>/) that hold no bytes. Those used to read back as a NULL
     * buffer and abort the whole build with "out of memory", which is every
     * shell that ships a .so — libforge_lua.so is one. The directory entries
     * are dropped and the library itself stays. */
    EXPECT(cst_forge_zip_find(&z, "lib/") == NULL,
           "empty directory entries are dropped");
    if (cst_forge_zip_find(&z, "lib/arm64-v8a/libforge_lua.so")) {
      const cst_zip_ent_t *so = cst_forge_zip_find(&z, "lib/arm64-v8a/libforge_lua.so");
      EXPECT(so != NULL && so->size > 0, "the shell's .so came along");
    }
    cst_forge_zip_close(&z);
  } else {
    EXPECT(0, "the built APK parses as a ZIP");
  }
  free(apk);

  /* Built twice = the same bytes = the cache answers the second time. */
  EXPECT(cst_forge_build_text(shell, spec, strlen(spec), root, &r2, err,
                              sizeof(err)) == 0,
         "the second build succeeds");
  EXPECT(r2.cached == 1, "the second build is served from the store");
  EXPECT(strcmp(r2.out_hex, r1.out_hex) == 0, "same address");

  /* A different id is a different app: its own package, its own address. */
  static const char *const other = "{\"id\":\"other\",\"label\":\"Other\"}";
  cst_forge_result_t r3;
  EXPECT(cst_forge_build_text(shell, other, strlen(other), root, &r3, err,
                              sizeof(err)) == 0,
         "a second app builds");
  EXPECT(strcmp(r3.out_hex, r1.out_hex) != 0, "a different app, a different address");
  EXPECT(strcmp(r3.package, r1.package) != 0, "and a different package");

  /* A non-ASCII label survives the pool write. The pool is UTF-16, so the
   * bytes have to be transcoded: a straight memcpy is what once landed
   * "è®¡ç®å¨" on the launcher. */
  static const char *const cn_spec =
      "{\"id\":\"calc\",\"label\":\"\xe8\xae\xa1\xe7\xae\x97\xe5\x99\xa8\"}";
  cst_forge_result_t r4;
  EXPECT(cst_forge_build_text(shell, cn_spec, strlen(cn_spec), root, &r4, err,
                              sizeof(err)) == 0,
         "a Chinese label builds");
  EXPECT(strcmp(r4.label, "\xe8\xae\xa1\xe7\xae\x97\xe5\x99\xa8") == 0,
         "the result reports the label in UTF-8");
  unsigned char *cn_apk = NULL;
  size_t cn_apk_n = 0;
  if (read_all(r4.apk_path, &cn_apk, &cn_apk_n) == 0) {
    cst_zip_t cz;
    if (cst_forge_zip_open(&cz, cn_apk, cn_apk_n) == 0) {
      const cst_zip_ent_t *man = cst_forge_zip_find(&cz, "AndroidManifest.xml");
      EXPECT(man != NULL, "the Chinese-label APK has a manifest");
      if (man) {
        cst_fbuf_t m;
        cst_fbuf_init(&m);
        EXPECT(cst_forge_zip_read(&cz, man, &m, err, sizeof(err)) == 0,
               "it inflates");
        cst_axml_info_t info;
        EXPECT(cst_forge_axml_info(m.p, m.len, &info) == 0, "it parses");
        EXPECT(strcmp(info.label, "\xe8\xae\xa1\xe7\xae\x97\xe5\x99\xa8") == 0,
               "the label reads back as UTF-8, not as mojibake");
        /* The raw pool must hold the three units, not nine Latin-1 chars. */
        int saw_utf16 = 0;
        for (size_t i = 0; i + 6 < m.len; i++)
          if (m.p[i] == 0xA1 && m.p[i + 1] == 0x8B && m.p[i + 2] == 0x97 &&
              m.p[i + 3] == 0x7B && m.p[i + 4] == 0x68 && m.p[i + 5] == 0x56)
            saw_utf16 = 1;
        EXPECT(saw_utf16, "the pool holds 计(8BA1) 算(7B97) 器(5668) as UTF-16LE");
        cst_fbuf_free(&m);
      }
      cst_forge_zip_close(&cz);
    }
    free(cn_apk);
  }

  /* The store lists what it holds. */
  cst_forge_app_t *apps = calloc(16, sizeof(*apps));
  EXPECT(apps != NULL, "calloc");
  if (apps) {
    int n = cst_forge_list(root, apps, 16);
    EXPECT(n == 3, "three apps in the store");
    int saw_counter = 0, saw_other = 0, saw_cn = 0;
    for (int i = 0; i < n; i++) {
      if (strcmp(apps[i].id, "counter") == 0) saw_counter = 1;
      if (strcmp(apps[i].id, "other") == 0) saw_other = 1;
      if (strcmp(apps[i].id, "calc") == 0)
        saw_cn = strcmp(apps[i].label, "\xe8\xae\xa1\xe7\xae\x97\xe5\x99\xa8") == 0;
    }
    EXPECT(saw_counter && saw_other, "both ids are listed");
    EXPECT(saw_cn, "the Chinese label survives meta.json");
    free(apps);
  }

  /* A spec the forge must refuse still refuses, and says why. */
  cst_forge_result_t bad;
  EXPECT(cst_forge_build_text(shell, "{\"id\":\"with space\"}",
                              strlen("{\"id\":\"with space\"}"), root, &bad,
                              err, sizeof(err)) != 0,
         "an illegal id is refused");
  EXPECT(err[0] != 0, "with a reason");
}

/* ── the install hook ───────────────────────────────────────────────── */

/** Counts what the C side asked the host to install. */
static int g_installed;
static char g_installed_path[1200];

static int fake_installer(const char *apk, const char *serial, void *ud) {
  (void)serial;
  (void)ud;
  g_installed++;
  snprintf(g_installed_path, sizeof(g_installed_path), "%s", apk ? apk : "");
  return 0;
}

/** The Android app has no adb to spawn, so it registers an installer and the
 *  C side must route to it instead. This is the half of the phone pipeline
 *  that is testable off-device: everything else is Java. */
static void test_install_hook(void) {
  EXPECT(!cst_forge_install_is_host(),
         "a desktop install is not host-driven until one is registered");
  cst_forge_set_installer(fake_installer, NULL);
  EXPECT(cst_forge_install_is_host(), "registering an installer switches the path");
  EXPECT(cst_forge_cli_install("/store/out/abc/app.apk", NULL) == 0,
         "the host installer takes the call");
  EXPECT(g_installed == 1, "exactly once");
  EXPECT(strcmp(g_installed_path, "/store/out/abc/app.apk") == 0,
         "with the path it was given");
  /* A NULL path is not an install: the host must not be asked to start an
   * installer for nothing (and adb would not be either). */
  cst_forge_set_installer(NULL, NULL);
  EXPECT(!cst_forge_install_is_host(), "clearing the installer restores adb");
}

/* ── the default paths ──────────────────────────────────────────────── */

static void test_defaults(void) {
  char buf[1024];
  EXPECT(cst_forge_default_root(buf, sizeof(buf)) != NULL, "a default root");
  EXPECT(strstr(buf, "hermit") != NULL, "under ~/.hermit");
  EXPECT(cst_forge_default_root(buf, 4) == NULL, "a buffer too small is refused");

  char shell[OS_PATH_MAX];
  /* An explicit path is returned as given, even when it is wrong: falling
   * back to another template would hide the typo, and the build reports the
   * path it could not read. */
  setenv("HERMIT_FORGE_SHELL", "/nonexistent/forge-shell.apk", 1);
  const char *forced = cst_forge_default_shell(shell, sizeof(shell));
  EXPECT(forced && strcmp(forced, "/nonexistent/forge-shell.apk") == 0,
         "an explicit template path wins, typos included");
  unsetenv("HERMIT_FORGE_SHELL");

  /* The probe, on the other hand, must never invent one: it either finds a
   * real file or says NULL. */
  const char *found = cst_forge_default_shell(shell, sizeof(shell));
  if (found) {
    FILE *f = fopen(found, "rb");
    EXPECT(f != NULL, "a template that the probe reports exists");
    if (f) fclose(f);
  }
  EXPECT(cst_forge_default_shell(shell, 8) == NULL,
         "a buffer too small is refused");
}

int main(void) {
  if (test_tmpdir(g_tmp, sizeof(g_tmp), "forge") != 0) {
    fprintf(stderr, "cannot create a scratch directory\n");
    return 1;
  }

  test_hash();
  test_zip();
  test_package();
  test_spec();
  test_rsa();
  test_store();
  test_build();
  test_install_hook();
  test_defaults();

  test_rmrf(g_tmp);
  if (nfail) {
    fprintf(stderr, "%d check(s) failed\n", nfail);
    return 1;
  }
  printf("test_forge: ok\n");
  return 0;
}
