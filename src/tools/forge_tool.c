/* `forge_app`: turn a JSON spec into a real, installable APK.
 *
 * This is the agent-facing half of the forge. The library in src/forge/ is a
 * pure function — shell template + spec in, signed APK out — and everything
 * here is the part a tool needs on top: where the store is, which template to
 * graft onto, and what to tell the model (and the person reading the
 * transcript) about what came out.
 *
 * Two things are deliberately NOT here:
 *
 *   * installing. `adb install` is a shell tool's job and needs USB; a forged
 *     app is a file, and on a phone it is the same file the launcher picks up.
 *     Saying where it is beats guessing whether the device is attached.
 *   * editing the spec. That is writing JSON to a file, which is what
 *     write_file and edit_file already do; a forge tool that also tried to be
 *     an editor would be the wrong shape.
 *
 * The output is a line the model can act on (the store address, so a later
 * build of the same spec is recognised as cached) followed by the same facts
 * in a fixed order, because the transcript is what the person reads.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "cst_agent.h"
#include "cst_forge.h"
#include "cst_tools.h"
#include "cst_util.h"
#include "os_compat.h"
#include "tools_internal.h"

/** Read `rel` (workspace-relative, or absolute inside the workspace).
 *  Returns the bytes or NULL with a reason in `err`. */
static char *read_spec(const cst_tool_ctx_t *ctx, const char *rel, size_t *n,
                       char *err, size_t err_sz) {
  char full[OS_PATH_MAX];
  if (rel[0] == '/') {
    /* An absolute path is allowed only inside the workspace: the forge is
     * the agent's tool, not a way to read files a sandbox refused. */
    char root[OS_PATH_MAX], real[OS_PATH_MAX];
    if (os_realpath(ctx->workspace_root, root, sizeof(root)) != 0 ||
        os_realpath(rel, real, sizeof(real)) != 0) {
      snprintf(err, err_sz, "cannot read %.300s", rel);
      return NULL;
    }
    if (!os_path_under(root, real)) {
      snprintf(err, err_sz, "outside the workspace: %.300s", rel);
      return NULL;
    }
    snprintf(full, sizeof(full), "%s", real);
  } else {
    if (snprintf(full, sizeof(full), "%s/%s", ctx->workspace_root, rel) >=
        (int)sizeof(full)) {
      snprintf(err, err_sz, "path too long: %.300s", rel);
      return NULL;
    }
  }
  char *text = tool_slurp(full, n, 1024 * 1024);
  if (!text) snprintf(err, err_sz, "cannot read %.300s (missing or over 1 MiB)", rel);
  return text;
}

/** One app the store already holds, as a line: this is how `/forge list`
 *  reads, and the model gets the same shape so a repeat build is obvious. */
static void append_app(cst_buf_t *b, const cst_forge_app_t *a) {
  cst_buf_printf(b, "- %.8s  %s  v%d  %ld bytes\n", a->out_hex, a->label,
                 a->version_code, a->bytes);
}

static int forge_list(const cst_tool_ctx_t *ctx, cst_tool_result_t *r) {
  (void)ctx;
  char root[1024], err[256] = "";
  if (!cst_forge_default_root(root, sizeof(root)))
    return tool_set_result(r, "error: no forge store (HOME is not set)", 1);
  cst_forge_app_t *apps = calloc(256, sizeof(*apps));
  if (!apps) return tool_set_result(r, "error: out of memory", 1);
  int n = cst_forge_list(root, apps, 256);
  cst_buf_t b = {0};
  if (n <= 0) {
    cst_buf_printf(&b, "No forged apps yet in %s.\n", root);
    cst_buf_free(&b);
    free(apps);
    return tool_set_resultf(r, 0,
                            "no apps in the store (%s); build one from a spec",
                            root);
  }
  cst_buf_printf(&b, "Forged apps in %s (%d):\n", root, n);
  for (int i = 0; i < n; i++) append_app(&b, &apps[i]);
  cst_buf_printf(&b, "\nRebuild with app=\"<spec>\"; the same spec answers "
                     "cached and keeps its address.\n");
  free(apps);
  (void)err;
  return tool_take_buf(r, &b, 0);
}

/* The work: spec -> APK. Both the "build" and the "list" shapes come through
 * here so the tool has one place where the store, the template and the error
 * text are decided. */
static int forge_build(const cst_tool_ctx_t *ctx, const char *spec_rel,
                       cst_tool_result_t *r) {
  char root[1024], shell[OS_PATH_MAX], err[512] = "";
  if (!cst_forge_default_root(root, sizeof(root)))
    return tool_set_result(r, "error: no forge store (HOME is not set)", 1);
  if (!cst_forge_default_shell(shell, sizeof(shell)))
    return tool_set_result(
        r,
        "error: no shell template to graft onto — build one with "
        "`sh scripts/build_shell.sh` (or set HERMIT_FORGE_SHELL to a "
        "forge-shell-*.apk)",
        1);

  size_t sn = 0;
  char *spec = read_spec(ctx, spec_rel, &sn, err, sizeof(err));
  if (!spec) {
    cst_buf_t b = {0};
    cst_buf_printf(&b, "error: %s\n", err);
    cst_buf_puts(&b, "A spec is a JSON object: {\"id\":\"calc\",\"label\":"
                     "\"Counter\",\"screen\":{...}}. See docs/forge.md.\n");
    return tool_take_buf(r, &b, 1);
  }

  cst_forge_result_t res;
  memset(&res, 0, sizeof(res));
  if (cst_forge_build_text(shell, spec, sn, root, &res, err, sizeof(err)) !=
      0) {
    cst_buf_t b = {0};
    cst_buf_printf(&b, "error: forge failed: %s\n", err);
    cst_buf_puts(&b, "The spec is refused before anything is written; fix it "
                     "and call again. A label is measured in UTF-16 units "
                     "(1-31); a package name is derived from the id.\n");
    free(spec);
    return tool_take_buf(r, &b, 1);
  }
  free(spec);

  cst_buf_t b = {0};
  cst_buf_printf(&b, "%s %s (v%d, %ld bytes)\n", res.cached ? "cached" : "built",
                 res.label, res.version_code, res.apk_bytes);
  cst_buf_printf(&b, "package: %s\n", res.package);
  cst_buf_printf(&b, "sha256:  %s\n", res.out_hex);
  cst_buf_printf(&b, "apk:     %s\n", res.apk_path);
  cst_buf_puts(&b,
               "\nInstall it with `adb install -r <apk>` on a connected "
               "device, or open the file on the phone. Forging the same spec "
               "again answers `cached` and reuses this exact APK.\n");
  if (cst_forge_install_is_host())
    cst_buf_puts(&b,
                 "There is no adb here: open the forged app from the Web UI's "
                 "forge panel (`安装`) and confirm in the system installer.\n");
  return tool_take_buf(r, &b, 0);
}

static int forge_tool(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c,
                      cst_tool_result_t *r, void *ud) {
  (void)ud;
  const char *spec = tool_arg(c, "spec");
  if (spec && spec[0]) return forge_build(ctx, spec, r);
  return forge_list(ctx, r);
}

/* Not a judge of whether a build may run: forging writes an APK into the
 * store and touches nothing in the workspace, so it is a WRITE tool by the
 * permission taxonomy but one whose "preview" would be the whole build. */
int cst_tool_forge_register(void) {
  if (cst_tool_find("forge_app")) return 0;
  cst_tool_def_t d;
  memset(&d, 0, sizeof(d));
  d.name = "forge_app";
  d.desc =
      "Forge a real, independently installable Android APK from a JSON spec "
      "(the app's own package name, label, launcher icon and signature). "
      "`spec` is the path of a spec file in the workspace; omit it to list "
      "the apps already in the store. The spec's `screen` tree is drawn by a "
      "declarative renderer, so a whole app is data, not code: a `tick` "
      "block gives it a stopwatch or countdown, and `read`/`sensor`/`fetch`/"
      "`vibrate`/`open`/`share` actions reach the device. Read the forge "
      "skill before writing a spec.";
  d.schema_json =
      "{\"type\":\"object\",\"properties\":{"
      "\"spec\":{\"type\":\"string\",\"description\":\"workspace path of the "
      "spec JSON (omit to list already-forged apps)\"}},"
      "\"required\":[]}";
  d.perm = CST_TP_WRITE;
  d.run_ex = forge_tool;
  d.owner = "builtin:forge";
  return cst_tool_register(&d);
}
