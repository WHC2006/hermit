/* Refactoring tools: find_refs, rename_symbol (dry run + apply), syntax_check.
 * The scanner is text based, so these checks pin the matching rules that keep
 * a bulk rename safe: whole words, strings/comments counted separately, and
 * nothing written unless apply=true. */
#define _POSIX_C_SOURCE 200809L

#include "cst_agent.h"
#include "cst_tools.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cst_test_util.h"

static int nfail;
static char g_ws[256];

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static void wfile(const char *rel, const char *s) {
  char p[512];
  snprintf(p, sizeof(p), "%s/%s", g_ws, rel);
  FILE *fp = fopen(p, "wb");
  if (fp) {
    fputs(s, fp);
    fclose(fp);
  }
}

static const char *rfile(const char *rel) {
  static char buf[8192];
  char p[512];
  snprintf(p, sizeof(p), "%s/%s", g_ws, rel);
  FILE *fp = fopen(p, "rb");
  if (!fp)
    return "";
  size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
  buf[n] = 0;
  fclose(fp);
  return buf;
}

static ctl_tool_call_t mk(const char *name, ...) {
  ctl_tool_call_t c;
  memset(&c, 0, sizeof(c));
  snprintf(c.id, sizeof(c.id), "t");
  snprintf(c.name, sizeof(c.name), "%s", name);
  va_list ap;
  va_start(ap, name);
  const char *k;
  while ((k = va_arg(ap, const char *)) != NULL) {
    const char *v = va_arg(ap, const char *);
    ctl_arg_t *a = &c.args[c.nargs++];
    snprintf(a->key, sizeof(a->key), "%s", k);
    a->value = (char *)v;
    a->value_len = strlen(v);
  }
  va_end(ap);
  return c;
}

static cst_tool_result_t run(cst_tool_ctx_t *ctx, ctl_tool_call_t c) {
  cst_tool_result_t r;
  memset(&r, 0, sizeof(r));
  cst_tool_run(ctx, &c, &r);
  return r;
}

int main(void) {
  if (test_tmpdir(g_ws, sizeof(g_ws), "cst-refactor") != 0) {
    perror("tmpdir");
    return 1;
  }
  char p[512];
  snprintf(p, sizeof(p), "%s/src", g_ws);
  test_mkdir(p, 0755);
  wfile("src/a.c", "struct Class { int x; };\n"
                   "struct Class g;\n"
                   "const char *s = \"Class\";\n"
                   "// Class in a comment\n"
                   "struct Classy other;\n");
  wfile("src/b.h", "struct Class *make(void);\n");
  wfile("app.py", "class Class:\n    pass\n\nx = Class()\n");

  cst_tool_ctx_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.workspace_root = g_ws;

  /* 1. find_refs sees the class, the string and the comment, not Classy. */
  cst_tool_result_t r = run(&ctx, mk("find_refs", "symbol", "Class", NULL));
  EXPECT(r.out && strstr(r.out, "src/a.c"), "find_refs lists src/a.c");
  EXPECT(r.out && strstr(r.out, "app.py"), "find_refs lists app.py");
  EXPECT(r.out && !strstr(r.out, "Classy"), "whole word: Classy is skipped");
  EXPECT(r.out && strstr(r.out, "strings"), "strings counted separately");
  cst_tool_result_free(&r);

  /* 2. Dry run by default: nothing on disk changes. */
  char *before = strdup(rfile("src/a.c"));
  r = run(&ctx, mk("rename_symbol", "symbol", "Class", "new", "Klass", NULL));
  EXPECT(r.out && strstr(r.out, "dry run"), "rename defaults to a dry run");
  EXPECT(strcmp(before, rfile("src/a.c")) == 0, "dry run wrote nothing");
  free(before);
  cst_tool_result_free(&r);

  /* 3. apply + code_only: code renamed, string and comment untouched. */
  r = run(&ctx, mk("rename_symbol", "symbol", "Class", "new", "Klass",
                   "apply", "true", "code_only", "true", NULL));
  cst_tool_result_free(&r);
  const char *a = rfile("src/a.c");
  EXPECT(strstr(a, "struct Klass {") != NULL, "definition renamed");
  EXPECT(strstr(a, "struct Klass g;") != NULL, "use renamed");
  EXPECT(strstr(a, "\"Class\"") != NULL, "code_only keeps the string");
  EXPECT(strstr(a, "// Class in a comment") != NULL,
         "code_only keeps the comment");
  EXPECT(strstr(a, "Classy") != NULL, "neighbouring identifier untouched");
  EXPECT(strstr(rfile("src/b.h"), "struct Klass *make") != NULL,
         "header renamed");
  EXPECT(strstr(rfile("app.py"), "class Klass") != NULL, "python renamed");

  /* 4. Only the deliberate leftovers remain. */
  r = run(&ctx, mk("find_refs", "symbol", "Class", NULL));
  EXPECT(r.out && strstr(r.out, "src/a.c") &&
             !strstr(r.out, "struct Class g;"),
         "no code hits left after the rename");
  cst_tool_result_free(&r);

  /* 5. syntax_check: a parse failure is reported as one. */
  wfile("good.py", "x = 1\n");
  wfile("bad.py", "def f(:\n");
  r = run(&ctx, mk("syntax_check", "path", "good.py", NULL));
  EXPECT(r.out && strstr(r.out, "ok"), "good.py parses");
  cst_tool_result_free(&r);
  r = run(&ctx, mk("syntax_check", "path", "bad.py", NULL));
  EXPECT(r.out && strstr(r.out, "FAIL"), "bad.py fails");
  EXPECT(r.exit_code != 0, "a failed check is a failed tool call");
  cst_tool_result_free(&r);

  /* 6. No checker installed: the balance check still catches a broken file. */
  wfile("broken.lua", "local t = { a = 1\n");
  r = run(&ctx, mk("syntax_check", "path", "broken.lua", NULL));
  EXPECT(r.out && strstr(r.out, "FAIL"), "balance fallback catches it");
  cst_tool_result_free(&r);

  /* 7. The approval preview summarises the plan and writes nothing. */
  char *pre = strdup(rfile("src/a.c"));
  ctl_tool_call_t rc =
      mk("rename_symbol", "symbol", "Klass", "new", "Widget", NULL);
  char *pv = NULL;
  EXPECT(cst_tool_preview(&ctx, &rc, &pv) == 0 && pv &&
             strstr(pv, "rename `Klass` → `Widget`") &&
             strstr(pv, "src/a.c"),
         "preview names the rename and the files");
  free(pv);
  EXPECT(strcmp(pre, rfile("src/a.c")) == 0, "preview wrote nothing");
  free(pre);

  /* 8. move_file(fix_imports) repairs the includes that named the old path. */
  snprintf(p, sizeof(p), "%s/src/lib", g_ws);
  test_mkdir(p, 0755);
  snprintf(p, sizeof(p), "%s/src/app", g_ws);
  test_mkdir(p, 0755);
  wfile("src/lib/util.h", "#ifndef UTIL_H\n#define UTIL_H\n#endif\n");
  wfile("src/app/main.c",
        "#include \"../lib/util.h\"\nint main(void) { return 0; }\n");
  wfile("root.c", "#include \"src/lib/util.h\"\n");
  r = run(&ctx, mk("move_file", "from", "src/lib/util.h", "to",
                   "src/app/util.h", "fix_imports", "true", NULL));
  EXPECT(r.exit_code == 0, "move with fix_imports succeeds");
  EXPECT(r.out && strstr(r.out, "src/app/main.c"), "report names the fix");
  const char *m8 = rfile("src/app/main.c");
  EXPECT(strstr(m8, "#include \"util.h\"") != NULL,
         "importer-relative include follows the move");
  const char *r8 = rfile("root.c");
  EXPECT(strstr(r8, "#include \"src/app/util.h\"") != NULL,
         "root-relative include follows the move");
  cst_tool_result_free(&r);

  /* 9. Without the flag the includes are left exactly as they were. */
  wfile("src/lib/old.h", "#define OLD 1\n");
  wfile("src/app/keep.c", "#include \"../lib/old.h\"\n");
  r = run(&ctx, mk("move_file", "from", "src/lib/old.h", "to",
                   "src/app/old.h", NULL));
  const char *r9 = rfile("src/app/keep.c");
  EXPECT(strstr(r9, "../lib/old.h") != NULL,
         "default: imports are not touched");
  EXPECT(r.out && strstr(r.out, "fix_imports=true"),
         "default: the result points at the flag");
  cst_tool_result_free(&r);

  /* 10. JS: extension-less relative imports follow the move too. */
  snprintf(p, sizeof(p), "%s/src/web", g_ws);
  test_mkdir(p, 0755);
  wfile("src/lib/api.js", "export const api = 1;\n");
  wfile("src/web/view.js", "import { api } from '../lib/api';\n");
  r = run(&ctx, mk("move_file", "from", "src/lib/api.js", "to",
                   "src/app/api.js", "fix_imports", "true", NULL));
  const char *r10 = rfile("src/web/view.js");
  EXPECT(strstr(r10, "from '../app/api'") != NULL,
         "extension-less JS import follows the move");
  cst_tool_result_free(&r);

  /* 11. Python: dotted module paths in from/import lines. */
  snprintf(p, sizeof(p), "%s/pkg", g_ws);
  test_mkdir(p, 0755);
  wfile("pkg/a.py", "X = 1\n");
  wfile("main.py", "from pkg.a import X\nimport pkg.a\n");
  r = run(&ctx, mk("move_file", "from", "pkg/a.py", "to", "pkg/sub/a.py",
                   "fix_imports", "true", NULL));
  const char *r11 = rfile("main.py");
  EXPECT(strstr(r11, "from pkg.sub.a import X") != NULL,
         "python from-import follows the move");
  EXPECT(strstr(r11, "import pkg.sub.a") != NULL,
         "python plain import follows the move");
  cst_tool_result_free(&r);

  /* 12. A file that was already broken is reported as pre-existing, not as
   * damage the rename did. */
  wfile("src/broken_ref.py", "def f(:\n    Kelp = 1\n");
  wfile("src/uses_kelp.py", "Kelp = 2\n");
  r = run(&ctx, mk("rename_symbol", "symbol", "Kelp", "new", "Kelp2", "apply",
                   "true", NULL));
  EXPECT(r.exit_code == 0, "pre-existing parse errors do not fail the rename");
  EXPECT(r.out && strstr(r.out, "already failing"),
         "pre-existing errors are called out");
  EXPECT(r.out && !strstr(r.out, "NEW parse error"),
         "the rename is not blamed for them");
  cst_tool_result_free(&r);

  /* 13. verify=false skips the before/after checks entirely. */
  r = run(&ctx, mk("rename_symbol", "symbol", "Kelp2", "new", "Kelp3", "apply",
                   "true", "verify", "false", NULL));
  EXPECT(r.out && !strstr(r.out, "syntax:"), "verify=false skips the checks");
  EXPECT(strstr(rfile("src/uses_kelp.py"), "Kelp3") != NULL,
         "verify=false still writes");
  cst_tool_result_free(&r);

  if (nfail) {
    fprintf(stderr, "test_refactor: %d failed\n", nfail);
    return 1;
  }
  printf("test_refactor: ok\n");
  return 0;
}
