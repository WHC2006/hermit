#include "cst_modes.h"

#include "cJSON.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  cst_mode_info_t info;
  char *prompt;
} mode_entry_t;

static mode_entry_t g_modes[CST_MODES_MAX];
static int g_nmodes;
static int g_ready;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static int valid_id(const char *s) {
  if (!s || !s[0] || strlen(s) >= CST_MODE_ID_MAX)
    return 0;
  for (const char *p = s; *p; p++) {
    char c = *p;
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_' || c == '-'))
      return 0;
  }
  return 1;
}

static void fill_builtin(int i, cst_mode_info_t *m) {
  memset(m, 0, sizeof(*m));
  m->builtin = 1;
  m->source[0] = 0;
  snprintf(m->source, sizeof(m->source), "builtin");
  if (i == 0) {
    snprintf(m->id, sizeof(m->id), "coding");
    snprintf(m->label, sizeof(m->label), "Coding");
    snprintf(m->desc, sizeof(m->desc), "code framed: repo, build, tests (default)");
  } else if (i == 1) {
    snprintf(m->id, sizeof(m->id), "general");
    snprintf(m->label, sizeof(m->label), "General");
    snprintf(m->desc, sizeof(m->desc),
             "documents, data, research, everyday files");
  } else {
    snprintf(m->id, sizeof(m->id), "math");
    snprintf(m->label, sizeof(m->label), "Math");
    snprintf(m->desc, sizeof(m->desc),
             "derivations, proofs: step by step, checked");
    m->max_steps = 0;
  }
}

static void modes_init_locked(void) {
  if (g_ready)
    return;
  g_ready = 1;
  for (int i = 0; i < 3; i++) {
    fill_builtin(i, &g_modes[g_nmodes].info);
    g_modes[g_nmodes].prompt = NULL;
    g_nmodes++;
  }
}

/* Caller holds g_mu. */
static const mode_entry_t *find_locked(const char *id) {
  if (!id || !id[0])
    return NULL;
  for (int i = 0; i < g_nmodes; i++)
    if (strcmp(g_modes[i].info.id, id) == 0)
      return &g_modes[i];
  return NULL;
}

int cst_modes_register(const cst_mode_info_t *m) {
  if (!m || !valid_id(m->id))
    return -1;
  pthread_mutex_lock(&g_mu);
  modes_init_locked();
  if (find_locked(m->id) || g_nmodes >= CST_MODES_MAX) {
    pthread_mutex_unlock(&g_mu);
    return -1;
  }
  mode_entry_t *e = &g_modes[g_nmodes];
  memset(e, 0, sizeof(*e));
  e->info = *m;
  e->info.prompt = NULL;
  e->prompt = (m->prompt && m->prompt[0]) ? strdup(m->prompt) : NULL;
  e->info.prompt = e->prompt;
  if (!e->info.label[0])
    snprintf(e->info.label, sizeof(e->info.label), "%s", m->id);
  if (!e->info.source[0])
    snprintf(e->info.source, sizeof(e->info.source), "runtime");
  e->info.builtin = 0;
  g_nmodes++;
  pthread_mutex_unlock(&g_mu);
  return 0;
}

int cst_modes_clear_source(const char *source_prefix) {
  if (!source_prefix)
    return 0;
  size_t pl = strlen(source_prefix);
  int removed = 0;
  pthread_mutex_lock(&g_mu);
  modes_init_locked();
  int k = 0;
  for (int i = 0; i < g_nmodes; i++) {
    mode_entry_t *e = &g_modes[i];
    if (!e->info.builtin && pl &&
        strncmp(e->info.source, source_prefix, pl) == 0) {
      free(e->prompt);
      removed++;
      continue;
    }
    if (k != i)
      g_modes[k] = g_modes[i];
    k++;
  }
  for (int i = k; i < g_nmodes; i++)
    memset(&g_modes[i], 0, sizeof(g_modes[i]));
  g_nmodes = k;
  pthread_mutex_unlock(&g_mu);
  return removed;
}

int cst_modes_count(void) {
  pthread_mutex_lock(&g_mu);
  modes_init_locked();
  int n = g_nmodes;
  pthread_mutex_unlock(&g_mu);
  return n;
}

const cst_mode_info_t *cst_modes_at(int i) {
  pthread_mutex_lock(&g_mu);
  modes_init_locked();
  const cst_mode_info_t *m =
      (i >= 0 && i < g_nmodes) ? &g_modes[i].info : NULL;
  pthread_mutex_unlock(&g_mu);
  return m;
}

const cst_mode_info_t *cst_modes_find(const char *id) {
  pthread_mutex_lock(&g_mu);
  modes_init_locked();
  const mode_entry_t *e = find_locked(id);
  const cst_mode_info_t *m = e ? &e->info : NULL;
  pthread_mutex_unlock(&g_mu);
  return m;
}

static int csv_has(const char *csv, const char *name) {
  if (!csv || !name || !name[0])
    return 0;
  size_t n = strlen(name);
  for (const char *p = csv; *p;) {
    while (*p == ',' || *p == ' ' || *p == '\t')
      p++;
    const char *q = p;
    while (*q && *q != ',')
      q++;
    size_t w = (size_t)(q - p);
    while (w && (p[w - 1] == ' ' || p[w - 1] == '\t'))
      w--;
    if (w == n && strncmp(p, name, n) == 0)
      return 1;
    p = *q ? q + 1 : q;
  }
  return 0;
}

int cst_modes_tool_allowed(const cst_mode_info_t *m, const char *tool) {
  if (!m || !tool)
    return 1;
  if (m->tools_allow[0] && !csv_has(m->tools_allow, tool))
    return 0;
  if (m->tools_deny[0] && csv_has(m->tools_deny, tool))
    return 0;
  return 1;
}

char *cst_modes_json(void) {
  pthread_mutex_lock(&g_mu);
  modes_init_locked();
  cJSON *a = cJSON_CreateArray();
  for (int i = 0; a && i < g_nmodes; i++) {
    const mode_entry_t *e = &g_modes[i];
    cJSON *o = cJSON_CreateObject();
    if (!o)
      continue;
    cJSON_AddStringToObject(o, "id", e->info.id);
    cJSON_AddStringToObject(o, "label", e->info.label);
    cJSON_AddStringToObject(o, "description", e->info.desc);
    cJSON_AddStringToObject(o, "source", e->info.source);
    cJSON_AddBoolToObject(o, "builtin", e->info.builtin);
    if (e->info.max_steps)
      cJSON_AddNumberToObject(o, "max_steps", (double)e->info.max_steps);
    if (e->info.tools_allow[0])
      cJSON_AddStringToObject(o, "tools_allow", e->info.tools_allow);
    if (e->info.tools_deny[0])
      cJSON_AddStringToObject(o, "tools_deny", e->info.tools_deny);
    if (e->prompt)
      cJSON_AddBoolToObject(o, "has_prompt", 1);
    cJSON_AddItemToArray(a, o);
  }
  pthread_mutex_unlock(&g_mu);
  char *s = a ? cJSON_PrintUnformatted(a) : NULL;
  cJSON_Delete(a);
  return s;
}
