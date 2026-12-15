/* Skills: frontmatter, discovery order, prompt index, the skill tool and
 * path containment; skill pack install/update/list. */
#define _POSIX_C_SOURCE 200809L

#include "cst_agent.h"
#include "cst_forge.h"
#include "cst_skills.h"
#include "cst_tools.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cst_test_util.h"

static int nfail;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static char g_root[256];

static void put(const char *rel, const char *text) {
  char p[512];
  snprintf(p, sizeof(p), "%s/%s", g_root, rel);
  for (char *q = p + strlen(g_root) + 1; *q; q++) {
    if (*q == '/') {
      *q = 0;
      test_mkdir(p, 0755);
      *q = '/';
    }
  }
  FILE *fp = fopen(p, "wb");
  if (fp) {
    fputs(text, fp);
    fclose(fp);
  }
}

static void frontmatter(void) {
  char v[256];
  const char *t = "---\nname: \"pdf-tools\"\ndescription: >\n  Fill PDF\n  "
                  "forms.\ntools: [read_file, grep ]\nmodel: deepseek-pro\n"
                  "list:\n  - a\n  - b\nlit: |\n  one\n  two\n---\n\n# Body\n";
  CHECK(cst_fm_get(t, "name", v, sizeof(v)) && strcmp(v, "pdf-tools") == 0,
        "quoted value");
  CHECK(cst_fm_get(t, "description", v, sizeof(v)) &&
            strcmp(v, "Fill PDF forms.") == 0,
        "folded value");
  CHECK(cst_fm_get(t, "tools", v, sizeof(v)) &&
            strcmp(v, "read_file,grep") == 0,
        "flow list");
  CHECK(cst_fm_get(t, "list", v, sizeof(v)) && strcmp(v, "a,b") == 0,
        "block list");
  CHECK(cst_fm_get(t, "lit", v, sizeof(v)) && strcmp(v, "one\ntwo") == 0,
        "literal block");
  CHECK(!cst_fm_get(t, "nope", v, sizeof(v)), "missing key");
  CHECK(strcmp(cst_fm_body(t), "# Body\n") == 0, "body after fence");
  CHECK(strcmp(cst_fm_body("no frontmatter\n"), "no frontmatter\n") == 0,
        "no frontmatter: whole text");
  CHECK(!cst_fm_get("---\nname: x\n", "name", v, sizeof(v)),
        "unclosed frontmatter ignored");
}

int main(void) {
  frontmatter();

  if (test_tmpdir(g_root, sizeof(g_root), "cst-skills") != 0) {
    perror("tmpdir");
    return 1;
  }
  char ws[300], cfgdir[300];
  snprintf(ws, sizeof(ws), "%s/ws", g_root);
  snprintf(cfgdir, sizeof(cfgdir), "%s/cfg", g_root);
  setenv("XDG_CONFIG_HOME", cfgdir, 1);

  put("ws/.agent/skills/zeta/SKILL.md",
      "---\nname: zeta\ndescription: Last one alphabetically.\n---\nDo Z.\n");
  put("ws/.agent/skills/forms/SKILL.md",
      "---\nname: pdf-forms\ndescription: Fill PDF forms with the bundled "
      "script.\n---\n# PDF forms\n\nRun scripts/fill.py.\n");
  put("ws/.agent/skills/forms/scripts/fill.py", "print('fill')\n");
  put("ws/.agent/skills/forms/reference.md", "Field names...\n");
  put("ws/.claude/skills/plain/SKILL.md", "# Plain\n\nA skill without "
                                          "frontmatter.\n");
  put("cfg/cst-agent/skills/forms2/SKILL.md",
      "---\nname: pdf-forms\ndescription: shadowed by the workspace\n---\n");
  put("cfg/cst-agent/skills/userskill/SKILL.md",
      "---\nname: user-skill\ndescription: From the config dir.\n---\nU\n");
  put("ws/secret.txt", "top secret\n");
  {
    char link[512], target[512];
    snprintf(link, sizeof(link), "%s/ws/.agent/skills/forms/leak", g_root);
    snprintf(target, sizeof(target), "%s/ws/secret.txt", g_root);
    if (test_symlink(target, link) != 0)
      fprintf(stderr, "note: no symlinks here, escape check is partial\n");
  }

  cst_skill_t v[CST_SKILLS_MAX];
  int n = cst_skills_list(ws, v, CST_SKILLS_MAX);
  /* Four on disk plus four built-ins (debug-loop, forge, repro-then-fix,
   * verify-before-claim). Sorted by name. */
  CHECK(n == 8, "four skills on disk plus four built-ins");
  CHECK(n == 8 && strcmp(v[0].name, "debug-loop") == 0 &&
            strcmp(v[1].name, "forge") == 0 &&
            strcmp(v[2].name, "pdf-forms") == 0 &&
            strcmp(v[3].name, "plain") == 0 &&
            strcmp(v[4].name, "repro-then-fix") == 0 &&
            strcmp(v[5].name, "user-skill") == 0 &&
            strcmp(v[6].name, "verify-before-claim") == 0 &&
            strcmp(v[7].name, "zeta") == 0,
        "sorted by name, built-ins included");
  CHECK(n == 8 && strcmp(v[0].source, "builtin") == 0 &&
            strcmp(v[1].source, "builtin") == 0,
        "built-ins say where they came from");
  CHECK(n == 8 && strcmp(v[2].source, "workspace") == 0 &&
            strstr(v[2].desc, "bundled script"),
        "workspace wins over the config dir");
  CHECK(n == 8 && strcmp(v[3].source, "claude") == 0 &&
            strcmp(v[3].desc, "A skill without frontmatter.") == 0,
        ".claude skill, description from the body");
  /* Playbook bodies load through the skill tool path. */
  {
    int code = -1;
    char *body = cst_skill_read(ws, "debug-loop", NULL, &code);
    CHECK(code == 0 && body && strstr(body, "Reproduce"),
          "debug-loop builtin body");
    CHECK(code == 0 && body && strstr(body, ".hermit/debug-notes.md"),
          "debug-loop names the on-disk debug ledger");
    free(body);
    body = cst_skill_read(ws, "verify-before-claim", NULL, &code);
    CHECK(code == 0 && body && strstr(body, "not run:"),
          "verify-before-claim builtin body");
    free(body);
  }

  char *ix = cst_skills_index(ws);
  CHECK(ix && strstr(ix, "- pdf-forms: Fill PDF forms") &&
            strstr(ix, "- zeta: Last one"),
        "index lists name: description");
  free(ix);

  int code = -1;
  char *out = cst_skill_read(ws, "pdf-forms", NULL, &code);
  CHECK(code == 0 && out && strstr(out, "# PDF forms\n\nRun scripts/fill.py.") &&
            !strstr(out, "description:"),
        "SKILL.md body without frontmatter");
  CHECK(out && strstr(out, "- reference.md\n") &&
            strstr(out, "- scripts/fill.py\n"),
        "file list");
  free(out);
  out = cst_skill_read(ws, "pdf-forms", "scripts/fill.py", &code);
  CHECK(code == 0 && out && strstr(out, "print('fill')"), "read a skill file");
  free(out);
  out = cst_skill_read(ws, "pdf-forms", "../../../secret.txt", &code);
  CHECK(code == 1 && out && !strstr(out, "top secret"), "no ../ escape");
  free(out);
  out = cst_skill_read(ws, "pdf-forms", "leak", &code);
  CHECK(code == 1 && out && !strstr(out, "top secret"), "no symlink escape");
  free(out);
  out = cst_skill_read(ws, "missing", NULL, &code);
  CHECK(code == 1 && out && strstr(out, "pdf-forms, plain"),
        "unknown skill lists names");
  free(out);

  char *pr = cst_skill_prompt(ws, "zeta", "do the thing");
  CHECK(pr && strstr(pr, "<skill>") && strstr(pr, "Do Z.") &&
            strstr(pr, "do the thing"),
        "/skill prompt inlines the instructions");
  free(pr);

  /* tool + system prompt */
  CHECK(cst_skills_register_tool() == 0 && cst_tool_find("skill"),
        "skill tool registered");
  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", ws);
  ctl_tool_call_t c;
  memset(&c, 0, sizeof(c));
  snprintf(c.name, sizeof(c.name), "skill");
  c.nargs = 1;
  snprintf(c.args[0].key, sizeof(c.args[0].key), "name");
  c.args[0].value = "user-skill";
  c.args[0].value_len = strlen(c.args[0].value);
  cst_tool_ctx_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.workspace_root = ws;
  cst_tool_result_t r;
  memset(&r, 0, sizeof(r));
  cst_tool_run(&ctx, &c, &r);
  CHECK(r.exit_code == 0 && r.out && strstr(r.out, "skill user-skill (user)"),
        "skill tool runs");
  cst_tool_result_free(&r);
  char *sp = cst_agent_build_prompt(&cfg, CST_PROTO_NATIVE_EOS, NULL);
  CHECK(sp && strstr(sp, "Skills (call skill(name)") &&
            strstr(sp, "- user-skill: From the config dir."),
        "system prompt carries the index");
  free(sp);
  cfg.tool_profile = CST_TOOLS_MINIMAL;
  sp = cst_agent_build_prompt(&cfg, CST_PROTO_NATIVE_EOS, NULL);
  CHECK(sp && !strstr(sp, "Skills ("), "minimal prompt unchanged");
  free(sp);

  /* --- skill packs ------------------------------------------------------ */
  {
    char packdir[400], zip_path[420], err[300];
    snprintf(packdir, sizeof(packdir), "%s/pack-demo", g_root);
    put("pack-demo/manifest.json",
        "{\n"
        "  \"name\": \"pack-demo\",\n"
        "  \"version\": \"1.0.0\",\n"
        "  \"description\": \"A tiny installed pack for tests.\"\n"
        "}\n");
    put("pack-demo/SKILL.md",
        "---\nname: pack-demo\ndescription: A tiny installed pack for "
        "tests.\n---\n# Pack demo\n\nDo the pack thing.\n");
    put("pack-demo/notes.txt", "helper notes\n");

    cst_skill_pack_info_t info;
    memset(&info, 0, sizeof(info));
    CHECK(cst_skills_pack_install(packdir, NULL, &info, err, sizeof(err)) == 0,
          "install from directory pack");
    CHECK(strcmp(info.name, "pack-demo") == 0 &&
              strcmp(info.version, "1.0.0") == 0 && info.sha256[0] &&
              info.dir[0],
          "install fills name/version/fingerprint/dir");
    CHECK(cst_skills_pack_install(packdir, NULL, &info, err, sizeof(err)) != 0 &&
              strstr(err, "already installed"),
          "second install without update fails");

    cst_skill_t found;
    memset(&found, 0, sizeof(found));
    {
      cst_skill_t all[CST_SKILLS_MAX];
      int nn = cst_skills_list(ws, all, CST_SKILLS_MAX);
      int hit = 0;
      for (int i = 0; i < nn; i++) {
        if (strcmp(all[i].name, "pack-demo") == 0) {
          found = all[i];
          hit = 1;
        }
      }
      CHECK(hit && strcmp(found.source, "user") == 0, "installed pack is scanned");
    }
    int code2 = -1;
    char *body = cst_skill_read(ws, "pack-demo", NULL, &code2);
    CHECK(code2 == 0 && body && strstr(body, "Do the pack thing."),
          "skill tool path reads installed pack body");
    free(body);
    body = cst_skill_read(ws, "pack-demo", "notes.txt", &code2);
    CHECK(code2 == 0 && body && strstr(body, "helper notes"),
          "skill tool reads pack helper file");
    free(body);

    /* Build a zip with a wrong content sha256 → reject. */
    put("pack-demo/manifest.json",
        "{\n"
        "  \"name\": \"pack-demo\",\n"
        "  \"version\": \"1.0.1\",\n"
        "  \"description\": \"A tiny installed pack for tests.\",\n"
        "  \"sha256\": "
        "\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"\n"
        "}\n");
    CHECK(cst_skills_pack_update(packdir, NULL, &info, err, sizeof(err)) != 0 &&
              strstr(err, "sha256"),
          "update rejects mismatched content sha256");

    /* Honest zip: write via forge, install with pack_sha256 check. */
    put("pack-demo/manifest.json",
        "{\n"
        "  \"name\": \"pack-demo\",\n"
        "  \"version\": \"1.1.0\",\n"
        "  \"description\": \"Updated pack.\"\n"
        "}\n");
    put("pack-demo/SKILL.md",
        "---\nname: pack-demo\ndescription: Updated pack.\n---\n# Pack demo\n\n"
        "Updated body.\n");
    {
      /* Reuse install-from-dir path by updating from the directory. */
      CHECK(cst_skills_pack_update(packdir, NULL, &info, err, sizeof(err)) == 0,
            "update from directory");
      CHECK(strcmp(info.version, "1.1.0") == 0, "version bumped");
      body = cst_skill_read(ws, "pack-demo", NULL, &code2);
      CHECK(code2 == 0 && body && strstr(body, "Updated body."),
            "updated body visible");
      free(body);
    }

    /* Explicit zip + pack_sha256. */
    {
      char skill_md[] =
          "---\nname: zip-demo\ndescription: From a zip.\n---\nZip body.\n";
      char man[] = "{\n  \"name\": \"zip-demo\",\n  \"version\": \"0.1.0\",\n"
                   "  \"description\": \"From a zip.\"\n}\n";
      char notes[] = "z\n";
      cst_zip_new_ent_t ents[3];
      memset(ents, 0, sizeof(ents));
      ents[0].name = "manifest.json";
      ents[0].data = (const unsigned char *)man;
      ents[0].len = strlen(man);
      ents[0].deflate = 1;
      ents[1].name = "SKILL.md";
      ents[1].data = (const unsigned char *)skill_md;
      ents[1].len = strlen(skill_md);
      ents[1].deflate = 1;
      ents[2].name = "extra.md";
      ents[2].data = (const unsigned char *)notes;
      ents[2].len = strlen(notes);
      ents[2].deflate = 1;
      cst_fbuf_t zbuf;
      cst_fbuf_init(&zbuf);
      char zerr[128];
      CHECK(cst_forge_zip_write(&zbuf, ents, 3, zerr, sizeof(zerr)) == 0,
            "write skill pack zip");
      snprintf(zip_path, sizeof(zip_path), "%s/zip-demo.zip", g_root);
      FILE *fp = fopen(zip_path, "wb");
      CHECK(fp != NULL, "open zip path");
      if (fp) {
        fwrite(zbuf.p, 1, zbuf.len, fp);
        fclose(fp);
      }
      char hex[65];
      cst_forge_sha256_hex(zbuf.p, zbuf.len, hex);
      CHECK(cst_skills_pack_install(zip_path, "deadbeefdeadbeefdeadbeefdeadbeef"
                                              "deadbeefdeadbeefdeadbeefdeadbeef",
                                    &info, err, sizeof(err)) != 0 &&
                strstr(err, "sha256"),
            "wrong pack sha256 rejected");
      CHECK(cst_skills_pack_install(zip_path, hex, &info, err, sizeof(err)) ==
                0,
            "zip install with matching pack sha256");
      CHECK(strcmp(info.name, "zip-demo") == 0 &&
                strcmp(info.pack_sha256, hex) == 0,
            "pack_sha256 recorded");
      cst_fbuf_free(&zbuf);
    }

    cst_skill_pack_info_t packs[8];
    int np = cst_skills_pack_list(packs, 8);
    CHECK(np >= 2, "pack list sees installed packs");
    int saw_demo = 0, saw_zip = 0;
    for (int i = 0; i < np; i++) {
      if (strcmp(packs[i].name, "pack-demo") == 0)
        saw_demo = 1;
      if (strcmp(packs[i].name, "zip-demo") == 0)
        saw_zip = 1;
    }
    CHECK(saw_demo && saw_zip, "pack list names");

    /* Index still capped / includes the new skill. */
    char *ix2 = cst_skills_index(ws);
    CHECK(ix2 && strstr(ix2, "pack-demo") && strlen(ix2) <= CST_SKILL_INDEX_MAX,
          "index lists pack and stays ≤4KB");
    free(ix2);

    /* Escape in zip entry names. */
    {
      char man[] = "{\"name\":\"evil\",\"version\":\"1\",\"description\":\"x\"}";
      char skill[] = "---\nname: evil\n---\nnope\n";
      cst_zip_new_ent_t ents[3];
      memset(ents, 0, sizeof(ents));
      ents[0].name = "manifest.json";
      ents[0].data = (const unsigned char *)man;
      ents[0].len = strlen(man);
      ents[1].name = "SKILL.md";
      ents[1].data = (const unsigned char *)skill;
      ents[1].len = strlen(skill);
      ents[2].name = "../escape.txt";
      ents[2].data = (const unsigned char *)"x";
      ents[2].len = 1;
      cst_fbuf_t zbuf;
      cst_fbuf_init(&zbuf);
      char zerr[128];
      CHECK(cst_forge_zip_write(&zbuf, ents, 3, zerr, sizeof(zerr)) == 0,
            "evil zip writes");
      char evil_path[420];
      snprintf(evil_path, sizeof(evil_path), "%s/evil.zip", g_root);
      FILE *fp = fopen(evil_path, "wb");
      if (fp) {
        fwrite(zbuf.p, 1, zbuf.len, fp);
        fclose(fp);
      }
      CHECK(cst_skills_pack_install(evil_path, NULL, &info, err, sizeof(err)) !=
                    0 &&
                strstr(err, "unsafe"),
            "zip path escape rejected");
      cst_fbuf_free(&zbuf);
    }
  }

  if (test_rmrf(g_root) != 0)
    fprintf(stderr, "note: cleanup failed\n");
  if (nfail) {
    fprintf(stderr, "test_skills: %d failure(s)\n", nfail);
    return 1;
  }
  printf("test_skills: OK\n");
  return 0;
}
