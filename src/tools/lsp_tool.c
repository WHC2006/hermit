/* The `lsp` tool: one question to the language server this machine has.
 *
 * It is a thin wrapper over src/lsp.c — argument parsing, the action word,
 * and the note appended to edit results. The interesting decisions (which
 * server, how long to wait, what counts as an answer) live there.
 */
#define _POSIX_C_SOURCE 200809L

#include "cst_lsp.h"
#include "tools_internal.h"

#include <stdlib.h>
#include <string.h>

static int parse_action(const char *s, cst_lsp_action_t *out) {
  if (!s || !s[0] || strcmp(s, "diagnostics") == 0 ||
      strcmp(s, "check") == 0) {
    *out = CST_LSP_DIAGNOSTICS;
    return 0;
  }
  if (strcmp(s, "hover") == 0 || strcmp(s, "type") == 0) {
    *out = CST_LSP_HOVER;
    return 0;
  }
  if (strcmp(s, "definition") == 0 || strcmp(s, "goto") == 0) {
    *out = CST_LSP_DEFINITION;
    return 0;
  }
  if (strcmp(s, "symbols") == 0 || strcmp(s, "outline") == 0) {
    *out = CST_LSP_SYMBOLS;
    return 0;
  }
  return -1;
}

int cst_tool_lsp(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *call,
                 cst_tool_result_t *r) {
  cst_lsp_action_t act;
  if (parse_action(tool_arg(call, "action"), &act) != 0)
    return tool_set_result(
        r, "unknown action: use diagnostics, hover, definition or symbols", 1);
  const char *path = tool_arg(call, "path");
  if (!path || !path[0])
    return tool_set_result(r, "path is required", 1);

  char cmd[128], lang[64], why[240];
  if (cst_lsp_server_for(path, cmd, sizeof(cmd), lang, sizeof(lang), why,
                         sizeof(why)) != 0)
    return tool_set_resultf(r, 1,
                            "%s. Install the server for this language, or use "
                            "run_shell with the compiler directly.",
                            why);

  long line = tool_arg_long(call, "line", 0);
  long col = tool_arg_long(call, "column", 0);
  if ((act == CST_LSP_HOVER || act == CST_LSP_DEFINITION) && line <= 0)
    return tool_set_result(r, "hover and definition need a 1-based line", 1);

  char *text = NULL;
  size_t n = 0;
  char err[240];
  if (cst_lsp_ask(ctx->workspace_root, path, act, (int)line, (int)col, 0, &text,
                  &n, err, sizeof(err)) != 0)
    return tool_set_resultf(r, 1, "%s", err);

  cst_buf_t b = {0};
  cst_buf_printf(&b, "lsp: %s (%s)\n", cmd, lang);
  cst_buf_append(&b, text, n);
  free(text);
  return tool_take_buf(r, &b, 0);
}

/* Append the diagnostics of a file that was just written. The edit itself
 * already happened; a missing, slow or silent server only adds a line saying
 * so, never a failure. */
void cst_tool_lsp_annotate(const char *workspace, const char *path,
                           cst_tool_result_t *r) {
  if (!r || !r->out || !path || !path[0])
    return;
  char *extra = NULL;
  size_t n = 0;
  if (cst_lsp_annotate(workspace, path, 0, &extra, &n) != 0 || !extra)
    return;
  size_t old = r->out_len;
  char *joined = malloc(old + n + 1);
  if (!joined) {
    free(extra);
    return;
  }
  memcpy(joined, r->out, old);
  memcpy(joined + old, extra, n);
  joined[old + n] = 0;
  free(r->out);
  free(extra);
  r->out = joined;
  r->out_len = old + n;
}
