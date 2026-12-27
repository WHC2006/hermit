#ifndef CST_PLUGINS_H
#define CST_PLUGINS_H

/*
 * Plugins: <config>/plugins/<dir>/plugin.json (always loaded) and
 * <ws>/.agent/plugins/<dir>/plugin.json (only for trusted workspaces).
 *
 *   {"name": "jira", "version": "1.2", "description": "...",
 *    "tools": [{"name": "jira_search", "description": "...",
 *               "parameters": {JSON Schema},
 *               "command": ["python3", "search.py"],   (or a shell string)
 *               "perm": "read|write|shell|net", "perm_name": "delete",
 *               "timeout": 60,
 *               "env": {"TOKEN": "${JIRA_TOKEN}"}, "cwd": "scripts",
 *               "requires": ["python3"], "platforms": ["desktop"],
 *               "parallel": false, "enabled": true}],
 *    "hooks": {"before_tool": ["sh", "guard.sh"],
 *              "after_tool": "...", "turn_begin": "...",
 *              "turn_end": "...", "prompt": "...", "compact": "..."},
 *    "skills": "skills",
 *    "mcpServers": {"name": {"command": "...", "args": [], "env": {}}}}
 *
 * A tool call runs the command in the workspace with the arguments as JSON
 * on stdin (CST_PLUGIN_DIR / CST_WORKSPACE / CST_TOOL in the environment);
 * stdout + stderr is the result and the exit status its exit code. Relative
 * argv entries that exist in the plugin directory are made absolute.
 *
 * A hook is the same kind of subprocess with a different envelope: stdin is
 * {"hook": "<name>", "plugin": ..., "tool": ..., "args": {...},
 *  "output": "...", "exit_code": 0, "text": "...", "rc": 0}
 * and stdout may answer {"action": "allow"|"deny"|"rewrite",
 *  "args": {...}, "output": "...", "reason": "...",
 *  "next_cot": "..."}.
 * `next_cot` (turn_end / turn_begin mainly) is a short request-only nudge for
 * the *next* model step or turn; the core may ignore it when a higher-
 * priority nudge already applies (final / empty / idle / repair). Length is
 * capped; hooks stay fail-open: a crash, timeout or unparseable output never
 * blocks the agent, it only shows up as hook_error in /plugins. Only loaded
 * plugins (default tool profile, trusted workspace) have hooks, so a cloned
 * repository cannot run one before /plugins trust.
 */

#include "os_compat.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CST_PLUGINS_MAX 32
#define CST_PLUGIN_ERROR_MAX 8
#define CST_PLUGIN_ERR_LEN 200

typedef struct {
  char name[64];
  char version[32];
  char dir[OS_PATH_MAX];
  char source[16]; /* "user" | "workspace" */
  char desc[200];
  int ntools;
  int nmcp;
  int nhooks;
  int nskills_root; /* 1 when it adds a skills directory */
  int nerrors;
  char errors[CST_PLUGIN_ERROR_MAX][CST_PLUGIN_ERR_LEN];
  /* First hook that failed to answer (crash, timeout, bad JSON), "" when
   * fine. Hooks are fail-open, so this is the only trace of a broken one. */
  char hook_error[CST_PLUGIN_ERR_LEN];
} cst_plugin_info_t;

/* Load plugins; workspace ones only when ws_trusted. Returns the number of
 * plugins loaded; *untrusted (optional) counts skipped workspace plugins. */
int cst_plugins_load(const char *workspace, int ws_trusted, int *untrusted);
void cst_plugins_unload(void);
int cst_plugins_info(cst_plugin_info_t *out, int max);

/* --- lifecycle hooks ------------------------------------------------------ */

/* Where a plugin can step in. The names are the plugin.json keys, so
 * cst_plugin_hook_name() is what a hook sees in "hook". */
typedef enum {
  CST_PLUGIN_HOOK_BEFORE_TOOL = 0, /* may deny the call or rewrite its args */
  CST_PLUGIN_HOOK_AFTER_TOOL,      /* may rewrite the result text */
  CST_PLUGIN_HOOK_TURN_BEGIN,      /* one user message is about to run */
  CST_PLUGIN_HOOK_TURN_END,        /* the turn finished (rc 0 = ok) */
  CST_PLUGIN_HOOK_PROMPT,          /* may rewrite the system prompt */
  CST_PLUGIN_HOOK_COMPACT,         /* may rewrite a compaction summary */
  CST_PLUGIN_HOOK_AFTER_ANSWER,    /* final no-tool answer is about to end the turn */
  CST_PLUGIN_HOOK_COUNT
} cst_plugin_hook_t;

/* What a hook receives; every field may be NULL / 0. */
typedef struct {
  const char *workspace; /* the hooks run here (CST_WORKSPACE, sandbox root) */
  const char *tool;   /* before_tool / after_tool: the tool name */
  const char *args;   /* before_tool: the arguments as a JSON object text */
  const char *output; /* after_tool: the result; prompt/compact: the text */
  int exit_code;      /* after_tool: the tool's exit code */
  const char *text;   /* turn_begin: the user message; after_answer: request text */
  int rc;             /* turn_end: the turn's return code */
  int turn;           /* after_answer: current turn number */
  int step;           /* after_answer: current model step index */
  int tool_calls;     /* after_answer: tool calls in this answer */
  int has_tool_history; /* after_answer: session already ran a tool */
} cst_plugin_hook_in_t;

/* Cap for plugin next_cot (bytes of text after trim). Longer values are
 * truncated at a UTF-8 boundary; the core never persists this string. */
#define CST_PLUGIN_NEXT_COT_MAX 400
/* Cap for a hook-requested same-turn answer retry text (after_answer). */
#define CST_PLUGIN_RETRY_MAX 4096

/* What a hook answered. Every pointer is malloc'd (free with
 * cst_plugin_hook_out_free) and NULL when the hook did not set it. */
typedef struct {
  int deny;
  char *args;   /* rewritten argument object, before_tool */
  char *output; /* replaces the text: after_tool / prompt / compact */
  char *reason; /* why it denied, or NULL */
  /* Optional deferred CoT / nudge text for the next request (turn_end).
   * Request-only; never appended to the session. */
  char *next_cot;
  /* after_answer: continue the same turn with one more model step. */
  char *retry;
  /* after_answer: optional reasoning effort for the retry step. */
  char *effort;
  /* after_answer: drop the refused answer from history before retrying. */
  int shadow;
} cst_plugin_hook_out_t;

/* Run every plugin hook of this kind in plugin load order, each one seeing
 * the previous rewrite. Returns how many ran (0 when none is registered, or
 * when plugins are disabled). Never blocks on a broken hook. */
int cst_plugin_hook_run(cst_plugin_hook_t h, const cst_plugin_hook_in_t *in,
                        cst_plugin_hook_out_t *out);
void cst_plugin_hook_out_free(cst_plugin_hook_out_t *out);
/* "before_tool" | … | "compact"; "?" for an out-of-range value. */
const char *cst_plugin_hook_name(cst_plugin_hook_t h);
/* 1 when any plugin registered this hook (skip building the payload). */
int cst_plugin_hook_armed(cst_plugin_hook_t h);

#ifdef __cplusplus
}
#endif

#endif
