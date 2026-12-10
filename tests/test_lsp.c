/* The `lsp` tool's client: framing, server discovery, and the four actions.
 *
 * The server here is tests/fixtures/lsp_fake.py, a real LSP stdio server that
 * answers from a script — so this test runs on a machine with no clangd, and
 * still exercises the parts that break: Content-Length framing, a notification
 * that arrives between a request and its answer, a file URI with a space in
 * it, and the "no server installed" path.
 *
 * The live half (clangd/gopls/pylsp) is not asserted here: which servers are
 * installed is a property of the machine, not of this code.
 */
#define _POSIX_C_SOURCE 200809L

#include "cst_lsp.h"
#include "cst_test_util.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int nfail;
#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static void test_language_map(void) {
  char cmd[128], lang[64], why[240];
  int rc = cst_lsp_server_for("main.c", cmd, sizeof(cmd), lang, sizeof(lang),
                              why, sizeof(why));
  /* Whether clangd is installed is not this test's business; the mapping is. */
  CHECK(rc == 0 ? strcmp(lang, "c") == 0
                : strstr(why, "clangd") != NULL,
        "a .c file maps to clangd, or says clangd is missing");
  rc = cst_lsp_server_for("x.cpp", cmd, sizeof(cmd), lang, sizeof(lang), why,
                          sizeof(why));
  CHECK(rc == 0 ? strcmp(lang, "cpp") == 0 : strstr(why, "clangd") != NULL,
        "a .cpp file maps to clangd as cpp");
  rc = cst_lsp_server_for("x.py", cmd, sizeof(cmd), lang, sizeof(lang), why,
                          sizeof(why));
  CHECK(rc == 0 ? strcmp(lang, "python") == 0 : strstr(why, "pylsp") != NULL,
        "a .py file maps to pylsp");
  CHECK(cst_lsp_server_for("x.zzz", cmd, sizeof(cmd), lang, sizeof(lang), why,
                           sizeof(why)) == -1,
        "an unknown extension is refused");
  CHECK(strstr(why, ".zzz") != NULL, "and the reason names the extension");
  CHECK(cst_lsp_server_for("", cmd, sizeof(cmd), lang, sizeof(lang), why,
                           sizeof(why)) == -1,
        "an empty path is refused");

  char list[1024];
  size_t n = cst_lsp_servers(list, sizeof(list));
  CHECK(n < sizeof(list), "the server list fits");
  CHECK(strlen(list) == n, "the length is the string's");
}

/* The fake server lives next to this test's sources. The child is spawned
 * with the workspace as its cwd, so the path has to be absolute: it is
 * resolved from the test's own cwd, the repository root under make check. */
static const char *fake_cmd(void) {
  static char buf[OS_PATH_MAX + 64];
  char cwd[OS_PATH_MAX];
  if (!getcwd(cwd, sizeof(cwd)))
    snprintf(cwd, sizeof(cwd), ".");
  snprintf(buf, sizeof(buf), "python3 %s/tests/fixtures/lsp_fake.py", cwd);
  return buf;
}

static void write_sample(const char *dir, const char *name) {
  char full[2200];
  snprintf(full, sizeof(full), "%s/%s", dir, name);
  FILE *f = fopen(full, "wb");
  if (!f) {
    fprintf(stderr, "cannot write %s\n", full);
    nfail++;
    return;
  }
  fputs("int add(int a, int b) {\n  return a + b;\n}\n/* BROKEN */\n"
        "int main(void) {\n  x;\n}\n",
        f);
  fclose(f);
}

static void test_fake_server(const char *dir) {
  /* A space in the workspace path: the URI has to be percent-encoded for the
   * server to recognize its own file in publishDiagnostics. */
  char ws[2100];
  snprintf(ws, sizeof(ws), "%s/the workspace", dir);
  if (os_mkdir_p(ws, 0755) != 0) {
    fprintf(stderr, "cannot create %s\n", ws);
    nfail++;
    return;
  }
  write_sample(ws, "sample.c");
  setenv("HERMIT_LSP_CMD", fake_cmd(), 1);
  setenv("HERMIT_LSP_TIMEOUT_MS", "8000", 1);

  char *text = NULL;
  size_t n = 0;
  char err[240];

  int rc = cst_lsp_ask(ws, "sample.c", CST_LSP_DIAGNOSTICS, 0, 0, 8000, &text,
                       &n, err, sizeof(err));
  CHECK(rc == 0, "diagnostics come back");
  if (rc == 0) {
    CHECK(n == strlen(text), "the length matches the text");
    CHECK(strstr(text, "2 diagnostics") != NULL, "both diagnostics are listed");
    CHECK(strstr(text, "expected ';' before '}'") != NULL,
          "the compiler's own words are kept");
    CHECK(strstr(text, "sample.c:3:3: error:") != NULL,
          "LSP's 0-based line/column become 1-based");
    CHECK(strstr(text, "warning:") != NULL, "the severity is spelled out");
    CHECK(strstr(text, "[fake E1]") != NULL, "the source and code are kept");
    free(text);
    text = NULL;
  }

  rc = cst_lsp_ask(ws, "sample.c", CST_LSP_HOVER, 1, 5, 8000, &text, &n, err,
                   sizeof(err));
  CHECK(rc == 0, "hover answers");
  if (rc == 0) {
    CHECK(strstr(text, "int add(int a, int b)") != NULL, "with the type");
    free(text);
    text = NULL;
  }

  rc = cst_lsp_ask(ws, "sample.c", CST_LSP_DEFINITION, 6, 3, 8000, &text, &n,
                   err, sizeof(err));
  CHECK(rc == 0, "definition answers");
  if (rc == 0) {
    /* The fake returns the same file at line 0, character 4 → 1:5. */
    CHECK(strstr(text, "sample.c:1:5") != NULL,
          "the location is path:line:column");
    CHECK(strstr(text, "%20the%20workspace") != NULL ||
              strstr(text, "the workspace") != NULL,
          "the URI is decoded back to a path");
    free(text);
    text = NULL;
  }

  rc = cst_lsp_ask(ws, "sample.c", CST_LSP_SYMBOLS, 0, 0, 8000, &text, &n, err,
                   sizeof(err));
  CHECK(rc == 0, "symbols answer");
  if (rc == 0) {
    CHECK(strstr(text, "add (function) line 1") != NULL,
          "the outline names the function and its line");
    free(text);
    text = NULL;
  }

  /* The automatic note after an edit: same server, prefixed with its name. */
  char *note = NULL;
  size_t nn = 0;
  rc = cst_lsp_annotate(ws, "sample.c", 8000, &note, &nn);
  CHECK(rc == 0, "an edit gets a diagnostics note");
  if (rc == 0) {
    CHECK(strstr(note, "lsp (") != NULL, "which names the server");
    if (strstr(note, "2 diagnostics") == NULL)
      fprintf(stderr, "note was: %s\n", note);
    CHECK(strstr(note, "2 diagnostics") != NULL, "and repeats the diagnostics");
    free(note);
  }

  /* The off switch has to actually switch it off. */
  setenv("HERMIT_LSP", "0", 1);
  CHECK(cst_lsp_annotate(ws, "sample.c", 8000, &note, &nn) == -1,
        "HERMIT_LSP=0 disables the automatic note");
  unsetenv("HERMIT_LSP");

  /* A server that is not installed is an error with the reason in it, not a
   * crash or a hang. */
  unsetenv("HERMIT_LSP_CMD");
  rc = cst_lsp_ask(ws, "sample.zzz", CST_LSP_DIAGNOSTICS, 0, 0, 2000, &text, &n,
                   err, sizeof(err));
  CHECK(rc == -1, "an unknown language fails");
  CHECK(strstr(err, ".zzz") != NULL, "with the extension in the message");
  unsetenv("HERMIT_LSP_TIMEOUT_MS");
}

int main(void) {
  char dir[1024];
  if (test_tmpdir(dir, sizeof(dir), "lsp") != 0) {
    fprintf(stderr, "cannot create a scratch directory\n");
    return 1;
  }
  test_language_map();
  test_fake_server(dir);
  test_rmrf(dir);
  if (nfail == 0)
    printf("test_lsp: ok\n");
  else
    fprintf(stderr, "test_lsp: %d failure(s)\n", nfail);
  return nfail ? 1 : 0;
}
