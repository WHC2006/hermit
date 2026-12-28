#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "cst_worktree.h"
#include "cst_util.h"
#include "os_compat.h"
#include "cJSON.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
static pthread_mutex_t git_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned sequence;
int cst_worktree_path_allowed(const char *files, const char *path) {
  if (!path || !*path || os_path_is_abs(path) || strstr(path, "..") ||
      !strcmp(path, ".git") || !strncmp(path, ".git/", 5)) return 0;
  cJSON *a = cJSON_Parse(files ? files : "[]"); const cJSON *v; int ok = 0;
  cJSON_ArrayForEach(v, a) if (cJSON_IsString(v)) {
    char ebuf[1024];
    snprintf(ebuf, sizeof(ebuf), "%s", v->valuestring);
    size_t n = strlen(ebuf);
    while (n > 0 && ebuf[n - 1] == '/') n--;
    ebuf[n] = 0;
    if (!n) continue;
    if (!strcmp(ebuf, ".") || (strncmp(ebuf, path, n) == 0 &&
                               (path[n] == '/' || path[n] == '\0'))) ok = 1;
  }
  cJSON_Delete(a); return ok;
}
static void quote(cst_buf_t *b, const char *s) {
  cst_buf_puts(b, "'");
  for (; *s; s++) if (*s == '\'') cst_buf_puts(b, "'\\''"); else cst_buf_append(b, s, 1);
  cst_buf_puts(b, "'");
}
static char *run(const char *ws, cst_buf_t *cmd, int *code) {
  os_run_result_t r = {0};
  int rc = os_run_shell_c(ws, cmd->buf, 1024 * 1024, &r);
  *code = rc ? 1 : r.exit_code;
  char *out = r.out; r.out = NULL; os_run_result_free(&r); cst_buf_free(cmd);
  return out ? out : strdup("");
}
static void ensure_agent_gitignore(const char *ws) {
  char p[OS_PATH_MAX];
  if (snprintf(p, sizeof(p), "%s/.agent/.gitignore", ws) >= (int)sizeof(p))
    return;
  FILE *f = fopen(p, "rb");
  if (f) { fclose(f); return; }
  f = fopen(p, "wb");
  if (f) { fputs("*\n", f); fclose(f); }
}

static int paths(cst_buf_t *cmd, const char *json, const char *ws, int existing) {
  cJSON *a = cJSON_Parse(json ? json : "[]");
  if (!cJSON_IsArray(a) || !cJSON_GetArraySize(a)) { cJSON_Delete(a); return -1; }
  const cJSON *v;
  cJSON_ArrayForEach(v, a) {
    if (!cJSON_IsString(v) || !v->valuestring[0] || os_path_is_abs(v->valuestring) ||
        strstr(v->valuestring, "..") || !strcmp(v->valuestring, ".git") ||
        !strncmp(v->valuestring, ".agent", 6)) { cJSON_Delete(a); return -1; }
    if (existing) {
      char full[OS_PATH_MAX]; struct stat st;
      if (os_path_join(full, sizeof(full), ws, v->valuestring) || stat(full, &st)) continue;
    }
    cst_buf_puts(cmd, " "); quote(cmd, v->valuestring);
  }
  cJSON_Delete(a); return 0;
}
int cst_worktree_create(const char *ws, const char *files, char *out, size_t n, char *err, size_t en) {
  cst_buf_t validate = {0};
  if (paths(&validate, files, ws, 0)) { snprintf(err, en, "edit worker needs explicit workspace-relative files"); cst_buf_free(&validate); return -1; }
  cst_buf_free(&validate);
  pthread_mutex_lock(&git_mu);
  cst_buf_t probe = {0}; cst_buf_puts(&probe, "git rev-parse --show-toplevel");
  int probe_code; char *repo = run(ws, &probe, &probe_code);
  char canonical[OS_PATH_MAX]; os_realpath(ws, canonical, sizeof(canonical));
  size_t repo_len = strlen(repo); while (repo_len && (repo[repo_len - 1] == '\n' || repo[repo_len - 1] == '\r')) repo[--repo_len] = 0;
  int at_root = !probe_code && !strcmp(canonical, repo); free(repo);
  if (!at_root) { snprintf(err, en, "isolated edits require the Git repository root; use a direct/synchronous task here"); pthread_mutex_unlock(&git_mu); return -1; }
  char dir[OS_PATH_MAX], index[OS_PATH_MAX], meta[OS_PATH_MAX + 16];
  snprintf(dir, sizeof(dir), "%s/.agent/v2", ws);
  if (os_mkdir_p(dir, 0700) || snprintf(out, n, "%s/wt-%d-%u", dir, os_getpid(), ++sequence) >= (int)n) {
    snprintf(err, en, "cannot allocate worktree"); pthread_mutex_unlock(&git_mu); return -1;
  }
  ensure_agent_gitignore(ws);
  snprintf(index, sizeof(index), "%s.index", out);
  snprintf(meta, sizeof(meta), "%s.scope.json", out);
  cst_buf_t cmd = {0};
  cst_buf_puts(&cmd, "GIT_INDEX_FILE="); quote(&cmd, index); cst_buf_puts(&cmd, " git read-tree HEAD && GIT_INDEX_FILE=");
  quote(&cmd, index); cst_buf_puts(&cmd, " git add -u -- .");
  /* Include only explicitly scoped untracked inputs in the private checkpoint. */
  cst_buf_t add = {0}; paths(&add, files, ws, 1);
  if (add.len) { cst_buf_puts(&cmd, " && GIT_INDEX_FILE="); quote(&cmd, index); cst_buf_puts(&cmd, " git add -A --"); cst_buf_append(&cmd, add.buf, add.len); }
  cst_buf_free(&add);
  cst_buf_puts(&cmd, " && GIT_INDEX_FILE="); quote(&cmd, index); cst_buf_puts(&cmd, " git write-tree");
  int code; char *tree = run(ws, &cmd, &code);
  char hash[65] = ""; if (!code) sscanf(tree, "%64s", hash); free(tree);
  if (strlen(hash) != 40 && strlen(hash) != 64) { snprintf(err, en, "Git checkpoint failed; non-Git workspaces use the synchronous task tool"); remove(index); pthread_mutex_unlock(&git_mu); return -1; }
  cst_buf_printf(&cmd, "printf 'Hermit worker checkpoint\\n' | GIT_AUTHOR_NAME=Hermit GIT_AUTHOR_EMAIL=hermit@localhost GIT_COMMITTER_NAME=Hermit GIT_COMMITTER_EMAIL=hermit@localhost git commit-tree %s", hash);
  char *commit = run(ws, &cmd, &code); hash[0] = 0; if (!code) sscanf(commit, "%64s", hash); free(commit);
  if (strlen(hash) != 40 && strlen(hash) != 64) { snprintf(err, en, "cannot create private checkpoint"); remove(index); pthread_mutex_unlock(&git_mu); return -1; }
  cst_buf_puts(&cmd, "git worktree add --detach "); quote(&cmd, out); cst_buf_printf(&cmd, " %s", hash);
  char *log = run(ws, &cmd, &code); free(log);
  if (code) {
    cst_buf_t prune = {0}; cst_buf_puts(&prune, "git worktree prune");
    free(run(ws, &prune, &code));
    remove(index);
    snprintf(err, en, "git worktree add failed"); pthread_mutex_unlock(&git_mu); return -1;
  }
  int wrote = 0;
  FILE *f = fopen(meta, "wb");
  if (f) { wrote = (fputs(files, f) >= 0 && !ferror(f)); if (fclose(f) != 0) wrote = 0; }
  if (!wrote) {
    cst_buf_puts(&cmd, "git worktree remove --force "); quote(&cmd, out);
    free(run(ws, &cmd, &code));
    cst_buf_t prune = {0}; cst_buf_puts(&prune, "git worktree prune");
    free(run(ws, &prune, &code));
    remove(index); remove(meta);
    snprintf(err, en, "cannot write worktree scope manifest");
    pthread_mutex_unlock(&git_mu);
    return -1;
  }
  pthread_mutex_unlock(&git_mu); return 0;
}
int cst_worktree_remove(const char *ws, const char *wt) {
  char prefix[OS_PATH_MAX];
  if (!ws || !wt || snprintf(prefix, sizeof(prefix), "%s/.agent/v2/wt-", ws) >= (int)sizeof(prefix))
    return -1;
  size_t pl = strlen(prefix);
  if (strncmp(wt, prefix, pl) || !wt[pl] || !strcmp(wt + pl, ".") || !strcmp(wt + pl, "..") ||
      strchr(wt + pl, '/') || strchr(wt + pl, '\\')) return -1;
  pthread_mutex_lock(&git_mu);
  int code = 0;
  cst_buf_t cmd = {0};
  cst_buf_puts(&cmd, "git worktree remove --force "); quote(&cmd, wt);
  free(run(ws, &cmd, &code));
  cst_buf_t prune = {0};
  cst_buf_puts(&prune, "git worktree prune");
  free(run(ws, &prune, &code));
  pthread_mutex_unlock(&git_mu);

  char side[OS_PATH_MAX + 32];
  static const char *const exts[] = {".index", ".scope.json", ".patch",
                                     ".merge-index", ".merged.patch"};
  for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
    if (snprintf(side, sizeof(side), "%s%s", wt, exts[i]) < (int)sizeof(side))
      remove(side);
  }
  return 0;
}
char *cst_worktree_diff(const char *ws, const char *wt, int integrate, int *code) {
  char prefix[OS_PATH_MAX], meta[OS_PATH_MAX + 16];
  snprintf(prefix, sizeof(prefix), "%s/.agent/v2/wt-", ws);
  if (strncmp(wt, prefix, strlen(prefix)) || strchr(wt + strlen(prefix), '/') || strchr(wt + strlen(prefix), '\\')) { *code = 1; return strdup("error: worktree does not belong to this workspace"); }
  snprintf(meta, sizeof(meta), "%s.scope.json", wt);
  FILE *f = fopen(meta, "rb"); if (!f) { *code = 1; return strdup("error: missing scope manifest"); }
  char files[8192]; size_t len = fread(files, 1, sizeof(files) - 1, f); fclose(f); files[len] = 0;
  pthread_mutex_lock(&git_mu);
  cst_buf_t inspect = {0}; cst_buf_puts(&inspect, "git diff --name-only HEAD");
  char *changed = run(wt, &inspect, code);
  cst_buf_t oos = {0};
  char *save = NULL;
  for (char *p = strtok_r(changed, "\r\n", &save); p; p = strtok_r(NULL, "\r\n", &save)) {
    if (!cst_worktree_path_allowed(files, p)) {
      if (oos.len) cst_buf_puts(&oos, ", ");
      cst_buf_puts(&oos, p);
    }
  }
  free(changed);
  if (integrate != 0 && oos.len > 0) {
    cst_buf_free(&oos); *code = 1; pthread_mutex_unlock(&git_mu);
    return strdup("error: worker changed a tracked file outside its declared scope; delta not integrated");
  }
  char warn[1200] = "";
  if (oos.len > 0) {
    snprintf(warn, sizeof(warn),
             "warning: tracked changes outside declared scope (excluded from patch): %.900s\n",
             oos.buf);
  }
  cst_buf_free(&oos);
  cst_buf_t cmd = {0}; cst_buf_puts(&cmd, "git add -A --");
  if (paths(&cmd, files, wt, 0)) { cst_buf_free(&cmd); *code = 1; pthread_mutex_unlock(&git_mu); return strdup("error: invalid scope"); }
  char *log = run(wt, &cmd, code); free(log);
  if (*code) { *code = 1; pthread_mutex_unlock(&git_mu); return strdup("error: cannot stage scoped worker delta"); }
  cst_buf_puts(&cmd, "git diff --binary --full-index HEAD --"); paths(&cmd, files, wt, 0);
  char *patch = run(wt, &cmd, code);
  if (!integrate || *code) {
    if (warn[0] && !*code) {
      cst_buf_t out = {0}; cst_buf_puts(&out, warn); cst_buf_puts(&out, patch ? patch : "");
      free(patch); patch = cst_buf_steal(&out);
    }
    pthread_mutex_unlock(&git_mu); return patch;
  }
  if (!patch[0]) {
    free(patch);
    pthread_mutex_unlock(&git_mu);
    cst_worktree_remove(ws, wt);
    return strdup("integrated worker delta; user index unchanged");
  }
  char patchfile[OS_PATH_MAX + 16]; snprintf(patchfile, sizeof(patchfile), "%s.patch", wt);
  f = fopen(patchfile, "wb"); if (!f) { free(patch); *code = 1; pthread_mutex_unlock(&git_mu); return strdup("error: cannot export patch"); }
  fputs(patch, f); fclose(f); free(patch);
  /* Merge against a private index of the current working tree. Never change
   * the user's index and never leave conflict markers in their files. */
  char mergeindex[OS_PATH_MAX + 32]; snprintf(mergeindex, sizeof(mergeindex), "%s.merge-index", wt);
  cst_buf_puts(&cmd, "GIT_INDEX_FILE="); quote(&cmd, mergeindex); cst_buf_puts(&cmd, " git read-tree HEAD && GIT_INDEX_FILE=");
  quote(&cmd, mergeindex); cst_buf_puts(&cmd, " git add -u -- .");
  cst_buf_t add = {0}; paths(&add, files, ws, 1);
  if (add.len) { cst_buf_puts(&cmd, " && GIT_INDEX_FILE="); quote(&cmd, mergeindex); cst_buf_puts(&cmd, " git add -A --"); cst_buf_append(&cmd, add.buf, add.len); }
  cst_buf_free(&add);
  cst_buf_puts(&cmd, " && GIT_INDEX_FILE="); quote(&cmd, mergeindex); cst_buf_puts(&cmd, " git write-tree");
  log = run(ws, &cmd, code);
  char current[65] = ""; if (!*code) sscanf(log, "%64s", current); free(log);
  if (strlen(current) != 40 && strlen(current) != 64) { *code = 1; pthread_mutex_unlock(&git_mu); return strdup("error: cannot snapshot current files for integration"); }
  cst_buf_puts(&cmd, "GIT_INDEX_FILE="); quote(&cmd, mergeindex); cst_buf_puts(&cmd, " git apply --3way --cached "); quote(&cmd, patchfile);
  log = run(ws, &cmd, code);
  if (*code) { free(log); pthread_mutex_unlock(&git_mu); return strdup("integration conflict; original files and index unchanged; worktree and patch preserved"); }
  free(log);
  cst_buf_puts(&cmd, "GIT_INDEX_FILE="); quote(&cmd, mergeindex); cst_buf_printf(&cmd, " git diff --cached --binary --full-index %s --", current); paths(&cmd, files, ws, 0);
  log = run(ws, &cmd, code);
  if (*code) { pthread_mutex_unlock(&git_mu); return log; }
  if (!log[0]) {
    free(log);
    pthread_mutex_unlock(&git_mu);
    cst_worktree_remove(ws, wt);
    return strdup("integrated worker delta; user index unchanged");
  }
  char mergedfile[OS_PATH_MAX + 32]; snprintf(mergedfile, sizeof(mergedfile), "%s.merged.patch", wt);
  f = fopen(mergedfile, "wb");
  if (!f) { free(log); *code = 1; pthread_mutex_unlock(&git_mu); return strdup("error: cannot export merged delta"); }
  fputs(log, f); fclose(f); free(log);
  cst_buf_puts(&cmd, "git apply --check "); quote(&cmd, mergedfile); cst_buf_puts(&cmd, " && git apply "); quote(&cmd, mergedfile);
  log = run(ws, &cmd, code);
  pthread_mutex_unlock(&git_mu);
  if (*code) { if (!log[0]) { free(log); return strdup("integration conflict; worktree and patch preserved"); } return log; }
  free(log);
  cst_worktree_remove(ws, wt);
  return strdup("integrated worker delta; user index unchanged");
}
