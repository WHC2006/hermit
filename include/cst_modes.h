#ifndef CST_MODES_H
#define CST_MODES_H

/*
 * Dynamic working-mode registry (Hermit 1.5).
 *
 * Built-ins: coding (default), general, math. Packages (.hmpk) may register
 * additional modes with their own label, description, prompt template,
 * tool allow/deny lists and step budget. No caller should hardcode the set
 * of mode names; use cst_modes_* instead.
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CST_MODES_MAX 64
#define CST_MODE_ID_MAX 32
#define CST_MODE_LABEL_MAX 80
#define CST_MODE_DESC_MAX 240
#define CST_MODE_SOURCE_MAX 80
#define CST_MODE_TOOLS_MAX 512

typedef struct {
  char id[CST_MODE_ID_MAX];
  char label[CST_MODE_LABEL_MAX];
  char desc[CST_MODE_DESC_MAX];
  /* Prompt template (custom modes). NULL/empty for built-in modes, whose
   * wording lives in the built-in prompt fragments. */
  const char *prompt;
  char source[CST_MODE_SOURCE_MAX]; /* "builtin" or "package:<id>" */
  int builtin;
  long max_steps; /* 0 = use the default step budget */
  char tools_allow[CST_MODE_TOOLS_MAX]; /* comma separated, "" = all */
  char tools_deny[CST_MODE_TOOLS_MAX];  /* comma separated */
} cst_mode_info_t;

/* Register a mode. id must be [A-Za-z0-9_-]+ and unique. Strings in *m are
 * copied. Returns 0 on success, -1 on conflict/invalid input. */
int cst_modes_register(const cst_mode_info_t *m);
/* Remove package-registered modes whose source starts with prefix. */
int cst_modes_clear_source(const char *source_prefix);

int cst_modes_count(void);
const cst_mode_info_t *cst_modes_at(int i);
const cst_mode_info_t *cst_modes_find(const char *id);
/* 1 when the mode has an allow/deny list that permits tool. */
int cst_modes_tool_allowed(const cst_mode_info_t *m, const char *tool);
/* JSON array of mode descriptors (malloc'd, caller frees). */
char *cst_modes_json(void);

#ifdef __cplusplus
}
#endif

#endif
