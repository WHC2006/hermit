#ifndef CST_LSP_H
#define CST_LSP_H

/* Language servers: ask the machine's own compiler/analyzer server what it
 * thinks about a file, over the standard LSP stdio transport.
 *
 * Nothing is installed and nothing is downloaded. The check is "is clangd /
 * gopls / pylsp / rust-analyzer / typescript-language-server / lua-language-
 * server / bash-language-server / cmake-language-server on PATH", and the
 * server for a file is chosen by its extension. When none is installed the
 * tool says so and the rest of Hermit behaves exactly as before.
 *
 * The transport is JSON-RPC 2.0 with LSP's `Content-Length` framing on the
 * child's stdin/stdout — the same one-shot shape as `clangd --check`, not a
 * long-lived index. src/lsp.c has the reasoning.
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  CST_LSP_DIAGNOSTICS = 0, /* errors and warnings for the whole file */
  CST_LSP_HOVER,           /* type / docs at a position */
  CST_LSP_DEFINITION,      /* where the symbol at a position is defined */
  CST_LSP_SYMBOLS          /* document symbols: the file's outline */
} cst_lsp_action_t;

/** The server Hermit would use for `path`: 0 and `cmd` / `lang` filled, or
 *  -1 with a reason in `why` (unknown extension, no server on PATH). */
int cst_lsp_server_for(const char *path, char *cmd, size_t cmd_sz, char *lang,
                       size_t lang_sz, char *why, size_t why_sz);

/** 1 when at least one known language server is on PATH. */
int cst_lsp_any_server(void);

/** Every language this machine can serve, "LANG CMD" per line. Returns the
 *  number of bytes written (0 when none). */
size_t cst_lsp_servers(char *out, size_t out_sz);

/** One question about one file. `line` / `column` are 1-based and only used
 *  by hover and definition (0 for the other two). On success returns 0 with
 *  a malloc'd UTF-8 report in *out / *out_len; on failure -1 with a reason in
 *  err. Blocks for at most `timeout_ms` (<=0 means the default). */
int cst_lsp_ask(const char *workspace, const char *path, cst_lsp_action_t act,
                int line, int column, int timeout_ms, char **out,
                size_t *out_len, char *err, size_t err_sz);

/** Diagnostics for a file that was just written, as a short block to append
 *  to an edit tool's result. Returns 0 with a malloc'd text when a server is
 *  installed and answered, -1 when there is nothing to add (no server, LSP
 *  off via HERMIT_LSP=0, or the server timed out). */
int cst_lsp_annotate(const char *workspace, const char *path, int timeout_ms,
                     char **out, size_t *out_len);

/** Probe for the tool table: 0 when a server exists here, else -1 + why. */
int cst_lsp_available(char *why, size_t why_sz);

#ifdef __cplusplus
}
#endif

#endif
