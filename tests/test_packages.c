/* Package manager core (.hmpk): build/validate/inspect/install/stage/remove,
 * archive safety checks, and the dynamic mode registry. */
#define _POSIX_C_SOURCE 200809L

#include "cJSON.h"
#include "cst_forge.h"
#include "cst_modes.h"
#include "cst_pkg.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cst_test_util.h"

static int nfail;
#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static void put_file(const char *root, const char *rel, const char *data) {
  char p[4096];
  os_mkdir_p(root, 0755);
  snprintf(p, sizeof(p), "%s/%s", root, rel);
  for (char *q = p + strlen(root) + 1; *q; q++) {
    if (*q == '/') {
      *q = 0;
      os_mkdir_p(p, 0755);
      *q = '/';
    }
  }
  FILE *f = fopen(p, "wb");
  CHECK(f != NULL, "write fixture");
  if (f) {
    fwrite(data, 1, strlen(data), f);
    fclose(f);
  }
}

static const char *kManifest =
    "{\n"
    "  \"format\": \"hermit-package/1\",\n"
    "  \"id\": \"com.test.decl\",\n"
    "  \"name\": \"Declarative Test\",\n"
    "  \"version\": \"1.2.3\",\n"
    "  \"description\": \"test package\",\n"
    "  \"author\": \"tests\",\n"
    "  \"min_hermit_version\": \"1.5.0\",\n"
    "  \"package_api\": 1,\n"
    "  \"platforms\": [\"desktop\", \"android\"],\n"
    "  \"permissions\": [\"prompt.override\"],\n"
    "  \"contributes\": {\n"
    "    \"prompts\": [{\"id\": \"p1\", \"text\": \"hi from pkg\"}],\n"
    "    \"modes\": [{\"id\": \"decl-mode\", \"label\": \"Decl\", \"prompt\": "
    "\"mode prompt\"}]\n"
    "  }\n"
    "}\n";

static void test_declarative(void) {
  char tmp[1024], src[1200], out[1200], cfg[1200];
  CHECK(test_tmpdir(tmp, sizeof(tmp), "pkgtest") == 0, "tmpdir");
  snprintf(cfg, sizeof(cfg), "%s/config", tmp);
  os_mkdir_p(cfg, 0755);
  setenv("HERMIT_CONFIG_DIR", cfg, 1);
  snprintf(src, sizeof(src), "%s/src", tmp);
  snprintf(out, sizeof(out), "%s/decl.hmpk", tmp);
  put_file(src, "hmpk.json", kManifest);
  put_file(src, "prompts/p.md", "hello prompt");

  char err[CST_PKG_ERR_LEN] = "";
  CHECK(cst_pkg_build_dir(src, out, err, sizeof(err)) == 0, err);
  os_stat_t st;
  CHECK(os_lstat(out, &st) == 0 && st.is_reg, "built file exists");

  char sha[65] = "";
  CHECK(cst_pkg_validate(NULL, 0, sha, err, sizeof(err)) != 0,
        "empty archive rejected");
  FILE *f = fopen(out, "rb");
  unsigned char *buf = NULL;
  size_t len = 0;
  if (f) {
    fseek(f, 0, SEEK_END);
    len = (size_t)ftell(f);
    rewind(f);
    buf = malloc(len);
    fread(buf, 1, len, f);
    fclose(f);
  }
  CHECK(buf && len > 100, "read hmpk bytes");
  CHECK(cst_pkg_validate(buf, len, sha, err, sizeof(err)) == 0, err);
  CHECK(strlen(sha) == 64, "sha256 length");

  char *js = cst_pkg_inspect_json(buf, len, err, sizeof(err));
  CHECK(js != NULL, err);
  if (js) {
    cJSON *o = cJSON_Parse(js);
    const cJSON *id = o ? cJSON_GetObjectItemCaseSensitive(o, "id") : NULL;
    CHECK(cJSON_IsString(id) && strcmp(id->valuestring, "com.test.decl") == 0,
          "inspect id");
    const cJSON *cj = o ? cJSON_GetObjectItemCaseSensitive(o, "contributes") : NULL;
    const cJSON *pr = cj ? cJSON_GetObjectItemCaseSensitive(cj, "prompts") : NULL;
    const cJSON *md = cj ? cJSON_GetObjectItemCaseSensitive(cj, "modes") : NULL;
    CHECK(cJSON_IsArray(pr) && cJSON_GetArraySize(pr) == 1, "inspect prompts");
    CHECK(cJSON_IsArray(md) && cJSON_GetArraySize(md) == 1, "inspect modes");
    cJSON_Delete(o);
    free(js);
  }

  CHECK(cst_pkg_install_bytes(buf, len, "test.hmpk", sha, 0, err, sizeof(err)) !=
            0,
        "install requires yes=1");
  CHECK(cst_pkg_install_bytes(buf, len, "test.hmpk", "deadbeef", 1, err,
                              sizeof(err)) != 0,
        "sha mismatch rejected");
  CHECK(cst_pkg_install_bytes(buf, len, "test.hmpk", sha, 1, err, sizeof(err)) ==
            0,
        err);

  cst_pkg_info_t v[CST_PKG_MAX];
  int n = cst_pkg_list(v, CST_PKG_MAX);
  CHECK(n == 1 && strcmp(v[0].id, "com.test.decl") == 0 && v[0].enabled,
        "listed after install");
  char *gj = cst_pkg_get_json("com.test.decl", err, sizeof(err));
  CHECK(gj && strstr(gj, "com.test.decl"), "get_json");
  free(gj);

  CHECK(cst_pkg_enable("com.test.decl", 0, err, sizeof(err)) == 0, err);
  n = cst_pkg_list(v, CST_PKG_MAX);
  CHECK(n == 1 && !v[0].enabled, "disabled");
  CHECK(cst_pkg_enable("com.test.decl", 1, err, sizeof(err)) == 0, err);

  CHECK(cst_pkg_remove("com.test.decl", 1, err, sizeof(err)) == 0, err);
  n = cst_pkg_list(v, CST_PKG_MAX);
  CHECK(n == 0, "removed");

  /* staged upload flow (WebUI/Android bridge) */
  char tok[65] = "";
  CHECK(cst_pkg_stage_upload(buf, len, "up.hmpk", tok, err, sizeof(err)) == 0,
        err);
  CHECK(strcmp(tok, sha) == 0, "stage token is sha256");
  CHECK(cst_pkg_install_staged(tok, 0, err, sizeof(err)) != 0,
        "staged install requires yes");
  CHECK(cst_pkg_install_staged(tok, 1, err, sizeof(err)) == 0, err);
  CHECK(cst_pkg_remove("com.test.decl", 1, err, sizeof(err)) == 0, err);

  /* traversal archive rejected */
  cst_fbuf_t fb;
  cst_fbuf_init(&fb);
  unsigned char evil[] = "boom";
  cst_zip_new_ent_t ents[] = {
      {"hmpk.json", (const unsigned char *)kManifest, strlen(kManifest), 0},
      {"../evil.txt", evil, 4, 0},
  };
  err[0] = 0;
  CHECK(cst_forge_zip_write(&fb, ents, 2, err, sizeof(err)) == 0, err);
  err[0] = 0;
  CHECK(cst_pkg_validate(fb.p, fb.len, sha, err, sizeof(err)) != 0,
        "path traversal rejected");
  cst_fbuf_free(&fb);

  /* native shared object rejected */
  cst_fbuf_init(&fb);
  cst_zip_new_ent_t ents2[] = {
      {"hmpk.json", (const unsigned char *)kManifest, strlen(kManifest), 0},
      {"scripts/evil.so", evil, 4, 0},
  };
  CHECK(cst_forge_zip_write(&fb, ents2, 2, err, sizeof(err)) == 0, err);
  err[0] = 0;
  CHECK(cst_pkg_validate(fb.p, fb.len, sha, err, sizeof(err)) != 0,
        "native binary rejected");
  cst_fbuf_free(&fb);

  /* missing hmpk.json rejected */
  cst_fbuf_init(&fb);
  cst_zip_new_ent_t ents3[] = {{"readme.txt", evil, 4, 0}};
  CHECK(cst_forge_zip_write(&fb, ents3, 1, err, sizeof(err)) == 0, err);
  err[0] = 0;
  CHECK(cst_pkg_validate(fb.p, fb.len, sha, err, sizeof(err)) != 0,
        "missing manifest rejected");
  cst_fbuf_free(&fb);

  free(buf);
  test_rmrf(tmp);
}

static void test_modes(void) {
  CHECK(cst_modes_count() >= 3, "three builtins");
  CHECK(cst_modes_find("coding") != NULL, "coding");
  CHECK(cst_modes_find("general") != NULL, "general");
  CHECK(cst_modes_find("math") != NULL, "math");
  CHECK(cst_modes_find("nope") == NULL, "unknown mode");
  cst_mode_info_t m;
  memset(&m, 0, sizeof(m));
  snprintf(m.id, sizeof(m.id), "testmode");
  snprintf(m.label, sizeof(m.label), "Test Mode");
  snprintf(m.source, sizeof(m.source), "test:mode");
  snprintf(m.tools_allow, sizeof(m.tools_allow), "read_file,write_file");
  snprintf(m.tools_deny, sizeof(m.tools_deny), "write_file");
  char mp[] = "custom";
  m.prompt = mp;
  CHECK(cst_modes_register(&m) == 0, "register mode");
  CHECK(cst_modes_register(&m) != 0, "duplicate mode rejected");
  const cst_mode_info_t *mi = cst_modes_find("testmode");
  CHECK(mi != NULL && strcmp(mi->label, "Test Mode") == 0, "found mode");
  CHECK(cst_modes_tool_allowed(mi, "read_file"), "allow listed tool");
  CHECK(!cst_modes_tool_allowed(mi, "write_file"), "deny wins");
  CHECK(!cst_modes_tool_allowed(mi, "run_shell"), "not in allow list");
  char *js = cst_modes_json();
  CHECK(js && strstr(js, "testmode") && strstr(js, "coding"), "modes json");
  free(js);
  CHECK(cst_modes_clear_source("test:") == 1, "clear by source");
  CHECK(cst_modes_find("testmode") == NULL, "cleared");
}

int main(void) {
  test_declarative();
  test_modes();
  if (nfail) {
    fprintf(stderr, "%d failure(s)\n", nfail);
    return 1;
  }
  printf("test_packages: ok\n");
  return 0;
}
