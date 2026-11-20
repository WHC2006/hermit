/* Whole-project refactoring: find a symbol's references, rename it in bulk,
 * and check that the result still parses. The scanner is deliberately
 * language-light: an identifier match plus a per-line string/comment mask,
 * not a real parser. That is enough to make "rename this class" one call
 * instead of a dozen greps, and it never guesses beyond the bytes it sees. */
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cst_agent.h"
#include "cst_tools.h"
#include "cst_undo.h"
#include "os_compat.h"
#include "tools_internal.h"

#define MAX_SCAN_FILES 64
#define MAX_SCAN_BYTES (2 * 1024 * 1024)
#define MAX_REFS 400
#define MAX_RESULT (16 * 1024)
#define PREVIEW_MAX 1200 /* an approval prompt, not a report */

typedef enum {
  LANG_OTHER = 0,
  LANG_C,
  LANG_PY,
  LANG_JS,
  LANG_GO,
  LANG_RS,
  LANG_JAVA,
  LANG_RB,
  LANG_SH,
  LANG_PHP
} lang_t;

static const char *const SKIP_DIRS[] = {
    ".git",       "node_modules", "build",   "dist",   "target",
    "__pycache__", ".venv",       "venv",    ".tox",   ".mypy_cache",
    ".pytest_cache", "vendor",    ".gradle", "out",    NULL};

static int is_ident(int ch) {
  return isalnum((unsigned char)ch) || ch == '_' || ch == '$';
}

static lang_t lang_of(const char *rel) {
  const char *dot = strrchr(rel, '.');
  if (!dot)
    return LANG_OTHER;
  const char *e = dot + 1;
  if (!strcmp(e, "c") || !strcmp(e, "h") || !strcmp(e, "cc") ||
      !strcmp(e, "cpp") || !strcmp(e, "cxx") || !strcmp(e, "hpp") ||
      !strcmp(e, "hxx") || !strcmp(e, "m") || !strcmp(e, "mm"))
    return LANG_C;
  if (!strcmp(e, "py") || !strcmp(e, "pyi"))
    return LANG_PY;
  if (!strcmp(e, "js") || !strcmp(e, "jsx") || !strcmp(e, "ts") ||
      !strcmp(e, "tsx") || !strcmp(e, "mjs") || !strcmp(e, "cjs") ||
      !strcmp(e, "vue") || !strcmp(e, "svelte"))
    return LANG_JS;
  if (!strcmp(e, "go"))
    return LANG_GO;
  if (!strcmp(e, "rs"))
    return LANG_RS;
  if (!strcmp(e, "java") || !strcmp(e, "kt") || !strcmp(e, "kts") ||
      !strcmp(e, "cs") || !strcmp(e, "scala"))
    return LANG_JAVA;
  if (!strcmp(e, "rb"))
    return LANG_RB;
  if (!strcmp(e, "sh") || !strcmp(e, "bash") || !strcmp(e, "zsh"))
    return LANG_SH;
  if (!strcmp(e, "php"))
    return LANG_PHP;
  return LANG_OTHER;
}

/* Text that carries no symbol definitions worth scanning. */
static int skip_ext(const char *rel) {
  static const char *const bad[] = {
      "png", "jpg", "jpeg", "gif", "webp", "bmp", "ico", "pdf", "zip", "gz",
      "tgz", "xz", "bz2", "7z", "rar", "exe", "dll", "so", "a", "o", "obj",
      "class", "jar", "pyc", "woff", "woff2", "ttf", "otf", "mp3", "mp4",
      "mov", "avi", "wav", "lock", NULL};
  const char *dot = strrchr(rel, '.');
  if (!dot)
    return 1; /* no extension: binaries, data, extensionless scripts */
  for (int i = 0; bad[i]; i++)
    if (!strcasecmp(dot + 1, bad[i]))
      return 1;
  return 0;
}

static int comment_hash_lang(lang_t l) {
  return l == LANG_PY || l == LANG_SH || l == LANG_RB || l == LANG_PHP;
}

/* Marks each byte: 0 = code, 1 = string literal, 2 = comment. `state` carries
 * an open block comment across lines. Line based, so it stays cheap. */
static void mask_line(const char *s, size_t n, lang_t lang, int *state,
                      unsigned char *mask) {
  int q = 0; /* quote in force: '\'' or '"' */
  for (size_t i = 0; i < n; i++) {
    if (*state == 1) { /* inside a block comment */
      mask[i] = 2;
      if (s[i] == '*' && i + 1 < n && s[i + 1] == '/') {
        mask[i + 1] = 2;
        *state = 0;
        i++;
      }
      continue;
    }
    if (q) {
      mask[i] = 1;
      if (s[i] == '\\' && i + 1 < n) {
        mask[i + 1] = 1;
        i++;
        continue;
      }
      if (s[i] == q)
        q = 0;
      continue;
    }
    if (s[i] == '"' || s[i] == '\'' || (s[i] == '`' && lang == LANG_JS)) {
      q = s[i];
      mask[i] = 1;
      continue;
    }
    if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
      mask[i] = mask[i + 1] = 2;
      *state = 1;
      i++;
      continue;
    }
    if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
      for (size_t k = i; k < n; k++)
        mask[k] = 2;
      return;
    }
    if (s[i] == '#' && comment_hash_lang(lang) && lang != LANG_PHP) {
      /* Python/shell: '#' starts a comment at the start of a token. */
      if (i == 0 || isspace((unsigned char)s[i - 1])) {
        for (size_t k = i; k < n; k++)
          mask[k] = 2;
        return;
      }
    }
    mask[i] = 0;
  }
}

/* Does this line define `sym`? Cheap per-language prefixes; a "def" hit is
 * only a hint the agent should look at, never a decision it relies on. */
static int line_defines(const char *line, size_t n, lang_t lang,
                        const char *sym) {
  size_t sl = strlen(sym);
  static const char *const c_kw[] = {"class",  "struct", "enum",  "union",
                                     "typedef", "namespace", NULL};
  static const char *const py_kw[] = {"class", "def", NULL};
  static const char *const js_kw[] = {"class",  "function", "const",
                                      "let",    "var",      "interface",
                                      "type",   "enum",     NULL};
  static const char *const go_kw[] = {"type", "func", "var", "const", NULL};
  static const char *const rs_kw[] = {"struct", "enum",   "fn",
                                      "trait",  "type",   "mod",
                                      "const",  "static", NULL};
  static const char *const jv_kw[] = {"class", "interface", "enum",
                                      "record", "typedef",  NULL};
  static const char *const *kw = NULL;
  switch (lang) {
  case LANG_C: kw = c_kw; break;
  case LANG_PY: kw = py_kw; break;
  case LANG_JS: kw = js_kw; break;
  case LANG_GO: kw = go_kw; break;
  case LANG_RS: kw = rs_kw; break;
  case LANG_JAVA: kw = jv_kw; break;
  default: break;
  }
  for (size_t i = 0; kw && kw[i]; i++) {
    size_t kl = strlen(kw[i]);
    const char *p = line;
    while ((p = strstr(p, kw[i])) != NULL) {
      /* keyword must be a whole word */
      int ok_before = p == line || !is_ident((unsigned char)p[-1]);
      const char *after = p + kl;
      if (ok_before && *after && isspace((unsigned char)*after)) {
        const char *q = after;
        while (q < line + n && (*q == ' ' || *q == '\t'))
          q++;
        if ((size_t)(line + n - q) >= sl && !strncmp(q, sym, sl) &&
            (q + sl >= line + n || !is_ident((unsigned char)q[sl])))
          return 1;
      }
      p += kl;
    }
  }
  /* `#define X ...` and `X = ...` / `def X(` style assignments. */
  if (lang == LANG_C) {
    const char *d = strstr(line, "#define");
    if (d) {
      const char *q = d + 7;
      while (q < line + n && (*q == ' ' || *q == '\t'))
        q++;
      if ((size_t)(line + n - q) >= sl && !strncmp(q, sym, sl) &&
          (q + sl >= line + n || !is_ident((unsigned char)q[sl])))
        return 1;
    }
  }
  for (const char *p = line; (p = strstr(p, sym)) != NULL; p += sl) {
    /* p[-1] is only readable when the match is not at the very start of the
     * line; a line that begins with the symbol has no left neighbour. */
    if ((p > line && is_ident((unsigned char)p[-1])) ||
        (p + sl < line + n && is_ident((unsigned char)p[sl])))
      continue;
    const char *q = p + sl;
    while (q < line + n && (*q == ' ' || *q == '\t'))
      q++;
    if (q < line + n && *q == '=')
      return 1; /* assignment or default: treat as a definition site */
  }
  return 0;
}

typedef struct {
  char rel[1200];
  char *text;      /* original content */
  size_t len;
  char *rewritten; /* after rename; NULL when unchanged */
  int hits, defs, strings, comments;
} ref_file_t;

typedef struct {
  const char *path;  /* scan root, workspace-relative ("" = root) */
  const char *sym;
  const char *include;  /* comma list of globs, NULL = all */
  const char *exclude;  /* comma list of globs */
  int word, ignore_case, code_only;
} scan_opts_t;

static int glob_list_has(const char *list, const char *rel) {
  if (!list || !list[0])
    return 0;
  char buf[512];
  snprintf(buf, sizeof(buf), "%s", list);
  const char *base = strrchr(rel, '/');
  base = base ? base + 1 : rel;
  for (char *p = buf; p && *p;) {
    char *comma = strchr(p, ',');
    if (comma)
      *comma = 0;
    while (*p == ' ')
      p++;
    char *end = p + strlen(p);
    while (end > p && end[-1] == ' ')
      *--end = 0;
    /* cst_fnmatch: portable fnmatch(3) (MinGW has no <fnmatch.h>); '*' also
     * crosses '/' here, which is what the skip list wants. */
    if (*p && (cst_fnmatch(p, rel, 0) == 0 || cst_fnmatch(p, base, 0) == 0))
      return 1;
    p = comma ? comma + 1 : NULL;
  }
  return 0;
}

/* Whole-word (or substring) match of `sym` in `s`, case sensitivity per
 * opts. Returns byte offset of the next match at or after `from`, or -1. */
static long find_match(const char *s, size_t n, size_t from,
                       const scan_opts_t *o, size_t *mlen) {
  size_t sl = strlen(o->sym);
  if (!sl || from >= n)
    return -1;
  for (size_t i = from; i + sl <= n; i++) {
    int eq = o->ignore_case ? !strncasecmp(s + i, o->sym, sl)
                            : !strncmp(s + i, o->sym, sl);
    if (!eq)
      continue;
    if (o->word) {
      if (i > 0 && is_ident((unsigned char)s[i - 1]))
        continue;
      if (i + sl < n && is_ident((unsigned char)s[i + sl]))
        continue;
    }
    *mlen = sl;
    return (long)i;
  }
  return -1;
}

/* Rewrites one file's text, returning a new malloc'd buffer (or NULL when
 * nothing changed). Counts into `f`. */
static char *rewrite_text(const char *src, size_t n, lang_t lang,
                          const scan_opts_t *o, const char *rep,
                          ref_file_t *f, int *out_len) {
  cst_buf_t b = {0};
  unsigned char mask[4096];
  int state = 0;
  size_t line_start = 0, i = 0;
  *out_len = 0;
  while (i <= n) {
    size_t line_end = i;
    while (line_end < n && src[line_end] != '\n')
      line_end++;
    size_t len = line_end - line_start;
    size_t use = len > sizeof(mask) ? sizeof(mask) : len;
    mask_line(src + line_start, use, lang, &state, mask);
    size_t done = 0;
    while (done < len) {
      size_t mlen = 0;
      long at = find_match(src + line_start + done, len - done, 0, o, &mlen);
      if (at < 0)
        break;
      size_t pos = done + (size_t)at;
      int zone = pos < use ? mask[pos] : 0;
      if (zone == 1)
        f->strings++;
      else if (zone == 2)
        f->comments++;
      /* Keep string and comment hits only when they are code-looking: a
       * renamed class usually keeps its serialized name, so the caller gets
       * the choice through `code_only`. */
      if (zone && o->code_only) {
        cst_buf_append(&b, src + line_start + done, pos - done + mlen);
        done = pos + mlen;
        continue;
      }
      cst_buf_append(&b, src + line_start + done, pos - done);
      cst_buf_append(&b, rep, strlen(rep));
      f->hits++;
      done = pos + mlen;
    }
    cst_buf_append(&b, src + line_start + done, len - done);
    if (line_end < n) {
      cst_buf_append(&b, "\n", 1);
      i = line_end + 1;
      line_start = i;
    } else {
      break;
    }
  }
  if (!f->hits) {
    cst_buf_free(&b);
    return NULL;
  }
  *out_len = (int)b.len;
  return cst_buf_steal(&b);
}

static int dir_skip(const char *name) {
  for (int i = 0; SKIP_DIRS[i]; i++)
    if (!strcmp(name, SKIP_DIRS[i]))
      return 1;
  return 0;
}

static void scan_file(const cst_tool_ctx_t *ctx, const char *rel,
                      const scan_opts_t *o, const char *rep,
                      ref_file_t *files, int *nfiles, int *total_hits,
                      int *truncated, cst_buf_t *listing);

static void walk(const cst_tool_ctx_t *ctx, const char *dir_rel,
                 const scan_opts_t *o, const char *rep,
                 ref_file_t *files, int *nfiles, int *total_hits,
                 int *truncated, cst_buf_t *listing) {
  char full[2400];
  if (dir_rel[0])
    snprintf(full, sizeof(full), "%.1000s/%.1300s", ctx->workspace_root, dir_rel);
  else
    snprintf(full, sizeof(full), "%s", ctx->workspace_root);
  os_dir_t *d = os_dir_open(full);
  if (!d)
    return;
  const os_dirent_t *de;
  while ((de = os_dir_next(d)) != NULL) {
    const char *name = de->name;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
      continue;
    char child[1400];
    if (dir_rel[0])
      snprintf(child, sizeof(child), "%.1199s/%.190s", dir_rel, name);
    else
      snprintf(child, sizeof(child), "%s", name);
    char child_full[3400];
    snprintf(child_full, sizeof(child_full), "%.1000s/%.1300s",
             ctx->workspace_root, child);
    os_stat_t st;
    if (os_lstat(child_full, &st) != 0)
      continue;
    if (st.is_link)
      continue; /* never follow links out of the tree */
    if (st.is_dir) {
      if (name[0] == '.' || dir_skip(name))
        continue;
      if (glob_list_has(o->exclude, child))
        continue;
      walk(ctx, child, o, rep, files, nfiles, total_hits, truncated, listing);
      continue;
    }
    if (!st.is_reg)
      continue;
    scan_file(ctx, child, o, rep, files, nfiles, total_hits, truncated,
              listing);
  }
  os_dir_close(d);
}

static void scan_file(const cst_tool_ctx_t *ctx, const char *rel,
                      const scan_opts_t *o, const char *rep,
                      ref_file_t *files, int *nfiles, int *total_hits,
                      int *truncated, cst_buf_t *listing) {
  if (glob_list_has(o->exclude, rel))
    return;
  if (o->include && o->include[0] && !glob_list_has(o->include, rel))
    return;
  if (skip_ext(rel))
    return;
  if (*nfiles >= MAX_SCAN_FILES) {
    *truncated = 1;
    return;
  }
  char full[2400];
    snprintf(full, sizeof(full), "%.1000s/%.1300s", ctx->workspace_root, rel);
  os_stat_t st;
  if (os_lstat(full, &st) != 0 || st.size <= 0 || st.size > MAX_SCAN_BYTES)
    return;
  size_t len = 0;
  char *text = tool_slurp(full, &len, MAX_SCAN_BYTES);
  if (!text)
    return;
  if (tool_is_binary(text, len)) {
    free(text);
    return;
  }
  ref_file_t *f = &files[*nfiles];
  memset(f, 0, sizeof(*f));
  snprintf(f->rel, sizeof(f->rel), "%.1199s", rel);
  f->text = text;
  f->len = len;
  lang_t lang = lang_of(rel);
  int new_len = 0;
  char *rewritten = rewrite_text(text, len, lang, o, rep ? rep : o->sym, f,
                                 &new_len);
  if (!f->hits) { /* nothing here: drop the file entirely */
    free(text);
    f->text = NULL;
    return;
  }
  f->rewritten = rewritten;
  (*nfiles)++;
  *total_hits += f->hits;

  /* Listing: one section per file with `N|` lines the agent can act on. */
  cst_buf_printf(listing, "%s (%d)\n", rel, f->hits);
  unsigned char mask[4096];
  int state = 0;
  size_t line_start = 0, i = 0;
  int lineno = 0;
  while (i <= len && listing->len < MAX_RESULT) {
    size_t line_end = i;
    while (line_end < len && text[line_end] != '\n')
      line_end++;
    lineno++;
    size_t llen = line_end - line_start;
    size_t use = llen > sizeof(mask) ? sizeof(mask) : llen;
    mask_line(text + line_start, use, lang, &state, mask);
    size_t done = 0;
    while (done < llen) {
      size_t mlen = 0;
      long at = find_match(text + line_start + done, llen - done, 0, o, &mlen);
      if (at < 0)
        break;
      size_t pos = done + (size_t)at;
      int zone = pos < use ? mask[pos] : 0;
      if (!zone)
        f->defs += line_defines(text + line_start, llen, lang, o->sym);
      cst_buf_printf(listing, "  %d| %.*s\n", lineno,
                     (int)(llen > 160 ? 160 : llen), text + line_start);
      break; /* one line per hit, not per occurrence */
    }
    if (line_end < len) {
      i = line_end + 1;
      line_start = i;
    } else {
      break;
    }
  }
}

static int check_ident(const char *s) {
  if (!s || !s[0] || isdigit((unsigned char)s[0]))
    return 0;
  for (const char *p = s; *p; p++)
    if (!is_ident((unsigned char)*p))
      return 0;
  return 1;
}

/* Shared argument parsing: fills the scan options and yields the validated
 * old/new names. Returns 0 or an error message for the caller to report. */
static int scan_plan(const ctl_tool_call_t *c, scan_opts_t *o,
                     const char **old, const char **rep, char *err,
                     size_t err_sz) {
  *old = tool_arg(c, "symbol");
  if (!*old)
    *old = tool_arg(c, "old");
  *rep = tool_arg(c, "new");
  if (*rep && !(*rep)[0])
    *rep = NULL;
  if (!*old || !(*old)[0]) {
    snprintf(err, err_sz, "error: symbol is required");
    return -1;
  }
  if (!check_ident(*old)) {
    snprintf(err, err_sz, "error: symbol is not a plain identifier");
    return -1;
  }
  if (*rep && !check_ident(*rep)) {
    snprintf(err, err_sz, "error: new name is not a plain identifier (no "
                          "spaces, dots or operators)");
    return -1;
  }
  memset(o, 0, sizeof(*o));
  o->sym = *old;
  o->word = tool_arg_bool(c, "word", 1);
  o->ignore_case = tool_arg_bool(c, "ignore_case", 0);
  o->code_only = tool_arg_bool(c, "code_only", 0);
  o->include = tool_arg(c, "include");
  o->exclude = tool_arg(c, "exclude");
  return 0;
}

/* Defined next to the checkers below; rename_symbol calls it twice per file
 * to separate the errors it introduced from the ones already there. */
static int check_one(const cst_tool_ctx_t *ctx, const char *rel, char *detail,
                     size_t detail_sz);

static int run_rename(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c,
                      cst_tool_result_t *r, int apply_forced) {
  scan_opts_t o;
  const char *old = NULL, *rep = NULL;
  char err[192];
  if (scan_plan(c, &o, &old, &rep, err, sizeof(err)) != 0)
    return tool_set_result(r, err, 1);
  int renaming = rep != NULL;
  int apply = apply_forced || tool_arg_bool(c, "apply", 0);
  int verify = apply && tool_arg_bool(c, "verify", 1);

  ref_file_t files[MAX_SCAN_FILES];
  memset(files, 0, sizeof(files));
  int nfiles = 0, total = 0, truncated = 0;
  cst_buf_t listing = {0};
  const char *root = tool_arg(c, "path");
  walk(ctx, root && strcmp(root, ".") ? root : "", &o, renaming ? rep : NULL,
       files, &nfiles, &total, &truncated, &listing);
  if (!total) {
    for (int i = 0; i < nfiles; i++)
      free(files[i].text), free(files[i].rewritten);
    cst_buf_free(&listing);
    return tool_set_resultf(r, 0,
                            "no references to `%s` under `%s`%s", old,
                            root && root[0] ? root : ".",
                            o.word ? " as a whole word" : "");
  }

  /* Baseline before the rewrite, so the report can tell the parse errors this
   * rename introduced from the ones the tree already had. */
  int *was_bad = NULL;
  if (verify) {
    was_bad = calloc((size_t)nfiles, sizeof(int));
    if (!was_bad)
      verify = 0;
    for (int i = 0; verify && i < nfiles; i++) {
      char detail[2048];
      was_bad[i] = check_one(ctx, files[i].rel, detail, sizeof(detail));
    }
  }
  int wrote = 0;
  for (int i = 0; apply && i < nfiles; i++) {
    if (!files[i].rewritten)
      continue;
    char full[2400], sid[256], tag[64];
    snprintf(full, sizeof(full), "%.1000s/%.1300s", ctx->workspace_root,
             files[i].rel);
    if (ctx->agent) {
      cst_agent_undo_key(ctx->agent, sid, sizeof(sid), tag, sizeof(tag));
      cst_undo_snapshot(ctx->workspace_root, sid, tag, files[i].rel);
    }
    tool_write_whole(full, files[i].rewritten, strlen(files[i].rewritten));
    wrote++;
  }

  int defs = 0, strings = 0, comments = 0;
  for (int i = 0; i < nfiles; i++) {
    defs += files[i].defs;
    strings += files[i].strings;
    comments += files[i].comments;
  }
  cst_buf_t b = {0};
  if (renaming)
    cst_buf_printf(&b, "%s `%s` → `%s`", apply ? "renamed" : "dry run:", old,
                   rep);
  else
    cst_buf_printf(&b, "`%s`", old);
  cst_buf_printf(&b, ": %d reference%s in %d file%s", total,
                 total == 1 ? "" : "s", nfiles, nfiles == 1 ? "" : "s");
  if (defs)
    cst_buf_printf(&b, " (%d definition%s)", defs, defs == 1 ? "" : "s");
  if (strings || comments)
    cst_buf_printf(&b, " [%d in strings, %d in comments%s]", strings, comments,
                   o.code_only ? ", left alone" : ", rewritten");
  cst_buf_puts(&b, "\n");
  cst_buf_append(&b, listing.buf ? listing.buf : "", listing.len);
  if (truncated)
    cst_buf_printf(&b, "…(%d+ files: narrow with path/include)\n",
                   MAX_SCAN_FILES);
  if (b.len > MAX_RESULT) {
    b.len = cst_utf8_floor(b.buf, MAX_RESULT);
    b.buf[b.len] = 0;
    cst_buf_puts(&b, "…(list truncated)\n");
  }
  int rc = 0;
  if (!renaming)
    cst_buf_puts(&b, "— read the definition, then rename or edit with the "
                     "line numbers above\n");
  else if (!apply)
    cst_buf_puts(&b, "nothing was written — call again with apply=true to "
                     "perform the rename\n");
  else {
    cst_buf_printf(&b, "wrote %d file%s (undo with /undo)\n", wrote,
                   wrote == 1 ? "" : "s");
    if (verify) {
      int fresh = 0, pre = 0;
      for (int i = 0; i < nfiles; i++) {
        char detail[2048];
        if (!check_one(ctx, files[i].rel, detail, sizeof(detail)))
          continue;
        if (was_bad && was_bad[i]) {
          pre++;
          continue;
        }
        fresh++;
        if (fresh <= 5)
          cst_buf_printf(&b, "NEW parse error in %s\n%.1200s\n", files[i].rel,
                         detail);
      }
      cst_buf_printf(&b, "syntax: %d file%s checked, %d new failure%s", nfiles,
                     nfiles == 1 ? "" : "s", fresh, fresh == 1 ? "" : "s");
      if (pre)
        cst_buf_printf(&b, ", %d already failing before the rename", pre);
      cst_buf_puts(&b, "\n");
      if (fresh) {
        cst_buf_puts(&b, "the rename broke these files — fix them or /undo\n");
        rc = 1;
      }
    }
  }

  free(was_bad);
  for (int i = 0; i < nfiles; i++)
    free(files[i].text), free(files[i].rewritten);
  cst_buf_free(&listing);
  return tool_take_buf(r, &b, rc);
}

int cst_tool_find_refs(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c,
                       cst_tool_result_t *r) {
  return run_rename(ctx, c, r, 0);
}

int cst_tool_rename_symbol(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c,
                           cst_tool_result_t *r) {
  return run_rename(ctx, c, r, 0);
}

/* Approval preview: the same scan with apply off, trimmed to what a human can
 * read in a prompt before deciding. */
int cst_preview_rename_symbol(const cst_tool_ctx_t *ctx,
                              const ctl_tool_call_t *c, char **out) {
  scan_opts_t o;
  const char *old = NULL, *rep = NULL;
  char err[192];
  if (scan_plan(c, &o, &old, &rep, err, sizeof(err)) != 0) {
    *out = strdup(err);
    return -1;
  }
  ref_file_t files[MAX_SCAN_FILES];
  memset(files, 0, sizeof(files));
  int nfiles = 0, total = 0, truncated = 0;
  cst_buf_t listing = {0};
  const char *root = tool_arg(c, "path");
  walk(ctx, root && strcmp(root, ".") ? root : "", &o, rep, files, &nfiles,
       &total, &truncated, &listing);

  cst_buf_t b = {0};
  if (!total) {
    cst_buf_printf(&b, "no references to `%s`%s\n", old,
                   rep ? " — nothing to rename" : "");
  } else if (rep) {
    cst_buf_printf(&b, "rename `%s` → `%s`: %d reference%s in %d file%s\n",
                   old, rep, total, total == 1 ? "" : "s", nfiles,
                   nfiles == 1 ? "" : "s");
    size_t keep = listing.len > PREVIEW_MAX ? PREVIEW_MAX : listing.len;
    keep = cst_utf8_floor(listing.buf, keep);
    cst_buf_append(&b, listing.buf, keep);
    if (keep < listing.len)
      cst_buf_puts(&b, "…\n");
  } else {
    cst_buf_printf(&b, "%d reference%s to `%s` in %d file%s\n", total,
                   total == 1 ? "" : "s", old, nfiles, nfiles == 1 ? "" : "s");
  }
  if (truncated)
    cst_buf_printf(&b, "…(%d+ files: narrow with path/include)\n",
                   MAX_SCAN_FILES);

  for (int i = 0; i < nfiles; i++)
    free(files[i].text), free(files[i].rewritten);
  cst_buf_free(&listing);
  *out = cst_buf_steal(&b);
  return 0;
}

/* --- move_file: repair the imports that pointed at the old path ----------
 * A moved file leaves every include of it pointing at nothing. The repair is
 * a literal-path rewrite, so each file gets the needle/replacement pairs that
 * are true from *its* directory: root-relative, importer-relative, with and
 * without the extension, and the dotted module a Python file would import. */

typedef struct {
  char from[512];
  char to[512];
} pair_t;

#define PAIR_MAX 12

static int path_char(int ch) {
  return isalnum((unsigned char)ch) || ch == '_' || ch == '-' || ch == '.' ||
         ch == '/' || ch == '\\';
}

static int split_comp(char *s, char **v, int max) {
  int n = 0;
  char *p = s;
  while (*p && n < max) {
    while (*p == '/')
      p++;
    if (!*p)
      break;
    v[n++] = p;
    while (*p && *p != '/')
      p++;
    if (*p)
      *p++ = 0;
  }
  return n;
}

/* Path that reaches `target` from directory `from_dir`; both workspace
 * relative. No "./" prefix — the caller picks the style. */
static void rel_between(const char *from_dir, const char *target, char *out,
                        size_t sz) {
  char a[1024], b[1024];
  char *av[64], *bv[64];
  snprintf(a, sizeof(a), "%.1000s", from_dir);
  snprintf(b, sizeof(b), "%.1000s", target);
  int na = split_comp(a, av, 64), nb = split_comp(b, bv, 64);
  int common = 0;
  while (common < na && common < nb && !strcmp(av[common], bv[common]))
    common++;
  cst_buf_t o = {0};
  for (int i = common; i < na; i++)
    cst_buf_puts(&o, "../");
  for (int i = common; i < nb; i++) {
    if (i > common)
      cst_buf_puts(&o, "/");
    cst_buf_puts(&o, bv[i]);
  }
  snprintf(out, sz, "%.500s", o.buf ? o.buf : "");
  cst_buf_free(&o);
}

static void strip_ext(const char *in, char *out, size_t sz) {
  snprintf(out, sz, "%.500s", in);
  char *slash = strrchr(out, '/');
  char *dot = strrchr(out, '.');
  if (dot && (!slash || dot > slash) && strlen(dot) <= 8)
    *dot = 0;
}

static void to_dotted(const char *in, char *out, size_t sz) {
  char tmp[512];
  strip_ext(in, tmp, sizeof(tmp));
  snprintf(out, sz, "%.500s", tmp);
  for (char *p = out; *p; p++)
    if (*p == '/')
      *p = '.';
}

static void pair_add(pair_t *ps, int *n, const char *from, const char *to) {
  if (!from[0] || !to[0] || !strcmp(from, to) || strlen(from) < 2 ||
      *n >= PAIR_MAX)
    return;
  for (int i = 0; i < *n; i++)
    if (!strcmp(ps[i].from, from))
      return;
  snprintf(ps[*n].from, sizeof(ps[*n].from), "%.500s", from);
  snprintf(ps[*n].to, sizeof(ps[*n].to), "%.500s", to);
  (*n)++;
}

static int build_pairs(const char *dir, const char *old_rel,
                       const char *new_rel, pair_t *ps) {
  int n = 0;
  char or_[512], nr[512], orel[512], nrel[512], tmp[512], tmp2[512];
  pair_add(ps, &n, old_rel, new_rel); /* root relative */
  strip_ext(old_rel, tmp, sizeof(tmp));
  strip_ext(new_rel, tmp2, sizeof(tmp2));
  pair_add(ps, &n, tmp, tmp2);
  rel_between(dir, old_rel, orel, sizeof(orel)); /* importer relative */
  rel_between(dir, new_rel, nrel, sizeof(nrel));
  pair_add(ps, &n, orel, nrel);
  if (orel[0] && orel[0] != '.') {
    snprintf(or_, sizeof(or_), "./%.500s", orel);
    snprintf(nr, sizeof(nr), "./%.500s", nrel);
    pair_add(ps, &n, or_, nr); /* JS/TS style */
    strip_ext(or_, tmp, sizeof(tmp));
    strip_ext(nr, tmp2, sizeof(tmp2));
    pair_add(ps, &n, tmp, tmp2);
  }
  strip_ext(orel, tmp, sizeof(tmp));
  strip_ext(nrel, tmp2, sizeof(tmp2));
  pair_add(ps, &n, tmp, tmp2);
  to_dotted(old_rel, tmp, sizeof(tmp)); /* `from pkg.a import x` */
  to_dotted(new_rel, tmp2, sizeof(tmp2));
  pair_add(ps, &n, tmp, tmp2);
  return n;
}

static int starts_kw(const char *line, size_t len, const char *kw) {
  size_t i = 0, kl = strlen(kw);
  while (i < len && (line[i] == ' ' || line[i] == '\t'))
    i++;
  return i + kl <= len && !strncmp(line + i, kw, kl);
}

/* The needle has to stand alone: `./b` must not match `./build`. */
static int clean_bounds(const char *line, size_t len, size_t pos, size_t fl) {
  if (pos > 0 && path_char(line[pos - 1]))
    return 0;
  if (pos + fl < len && path_char(line[pos + fl]))
    return 0;
  return 1;
}

static long earliest(const char *line, size_t len, size_t from,
                     const pair_t *ps, int npairs, int *which) {
  long best = -1;
  for (int k = 0; k < npairs; k++) {
    size_t fl = strlen(ps[k].from);
    if (!fl)
      continue;
    const char *hit = strstr(line + from, ps[k].from);
    if (!hit)
      continue;
    long at = (long)(hit - line);
    if (at + (long)fl > (long)len)
      continue;
    if (best < 0 || at < best ||
        (at == best && fl > strlen(ps[*which].from))) {
      best = at;
      *which = k;
    }
  }
  return best;
}

static char *repath_text(const char *src, size_t n, lang_t lang,
                         const pair_t *ps, int npairs, int *edits,
                         cst_buf_t *listing) {
  cst_buf_t b = {0};
  unsigned char mask[4096];
  int state = 0;
  size_t line_start = 0, i = 0;
  int lineno = 0;
  while (i <= n) {
    size_t line_end = i;
    while (line_end < n && src[line_end] != '\n')
      line_end++;
    lineno++;
    const char *line = src + line_start;
    size_t len = line_end - line_start;
    size_t use = len > sizeof(mask) ? sizeof(mask) : len;
    mask_line(line, use, lang, &state, mask);
    int py = lang == LANG_PY && (starts_kw(line, len, "from ") ||
                                 starts_kw(line, len, "import "));
    int inc = lang == LANG_C && starts_kw(line, len, "#include");
    size_t done = 0;
    while (done < len) {
      int which = 0;
      long at = earliest(line, len, done, ps, npairs, &which);
      if (at < 0)
        break;
      size_t pos = (size_t)at, fl = strlen(ps[which].from);
      int zone = pos < use ? mask[pos] : 0;
      int ok = 0;
      if (zone == 1 && clean_bounds(line, len, pos, fl))
        ok = 1; /* a quoted path: #include "x", from './x', require 'x' */
      else if (zone == 0 && py && clean_bounds(line, len, pos, fl))
        ok = 1; /* python module path in `from a.b import c` */
      else if (zone == 0 && inc && pos > 0 && line[pos - 1] == '<' &&
               pos + fl < len && line[pos + fl] == '>')
        ok = 1; /* #include <x> */
      cst_buf_append(&b, line + done, pos - done);
      if (ok) {
        cst_buf_append(&b, ps[which].to, strlen(ps[which].to));
        (*edits)++;
        if (listing->len < MAX_RESULT)
          cst_buf_printf(listing, "  %d| %.*s\n", lineno,
                         (int)(len > 160 ? 160 : len), line);
      } else {
        cst_buf_append(&b, ps[which].from, fl);
      }
      done = pos + fl;
    }
    cst_buf_append(&b, line + done, len - done);
    if (line_end < n) {
      cst_buf_append(&b, "\n", 1);
      i = line_end + 1;
      line_start = i;
    } else {
      break;
    }
  }
  if (!*edits) {
    cst_buf_free(&b);
    return NULL;
  }
  return cst_buf_steal(&b);
}

static void repath_file(const cst_tool_ctx_t *ctx, const char *rel,
                        const char *old_rel, const char *new_rel, int *nf,
                        int *ne, cst_buf_t *report) {
  if (skip_ext(rel))
    return;
  char full[2400];
  snprintf(full, sizeof(full), "%.1000s/%.1300s", ctx->workspace_root, rel);
  size_t len = 0;
  char *text = tool_slurp(full, &len, MAX_SCAN_BYTES);
  if (!text)
    return;
  if (tool_is_binary(text, len)) {
    free(text);
    return;
  }
  char dir[1200];
  snprintf(dir, sizeof(dir), "%.1100s", rel);
  char *slash = strrchr(dir, '/');
  if (slash)
    *slash = 0;
  else
    dir[0] = 0;
  pair_t ps[PAIR_MAX];
  int np = build_pairs(dir, old_rel, new_rel, ps);
  int edits = 0;
  cst_buf_t listing = {0};
  char *out = repath_text(text, len, lang_of(rel), ps, np, &edits, &listing);
  if (out) {
    char sid[256], tag[64];
    if (ctx->agent) {
      cst_agent_undo_key(ctx->agent, sid, sizeof(sid), tag, sizeof(tag));
      cst_undo_snapshot(ctx->workspace_root, sid, tag, rel);
    }
    tool_write_whole(full, out, strlen(out));
    cst_buf_printf(report, "%s (%d)\n", rel, edits);
    cst_buf_append(report, listing.buf, listing.len);
    (*nf)++;
    *ne += edits;
  }
  cst_buf_free(&listing);
  free(out);
  free(text);
}

static void repath_walk(const cst_tool_ctx_t *ctx, const char *dir_rel,
                        const char *old_rel, const char *new_rel, int *nf,
                        int *ne, cst_buf_t *report) {
  char full[2400];
  if (dir_rel[0])
    snprintf(full, sizeof(full), "%.1000s/%.1300s", ctx->workspace_root,
             dir_rel);
  else
    snprintf(full, sizeof(full), "%s", ctx->workspace_root);
  os_dir_t *d = os_dir_open(full);
  if (!d)
    return;
  const os_dirent_t *de;
  while ((de = os_dir_next(d)) != NULL) {
    const char *name = de->name;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
      continue;
    char child[1400];
    if (dir_rel[0])
      snprintf(child, sizeof(child), "%.1199s/%.190s", dir_rel, name);
    else
      snprintf(child, sizeof(child), "%s", name);
    char child_full[3400];
    snprintf(child_full, sizeof(child_full), "%.1000s/%.1300s",
             ctx->workspace_root, child);
    os_stat_t st;
    if (os_lstat(child_full, &st) != 0)
      continue;
    if (st.is_link)
      continue;
    if (st.is_dir) {
      if (name[0] == '.' || dir_skip(name))
        continue;
      repath_walk(ctx, child, old_rel, new_rel, nf, ne, report);
      continue;
    }
    if (!st.is_reg || st.size <= 0 || st.size > MAX_SCAN_BYTES)
      continue;
    repath_file(ctx, child, old_rel, new_rel, nf, ne, report);
  }
  os_dir_close(d);
}

/* Called by move_file after a successful rename: rewrite every import that
 * still names the old location. Returns the number of files touched. */
int cst_refactor_repath(const cst_tool_ctx_t *ctx, const char *old_rel,
                        const char *new_rel, cst_buf_t *report) {
  char o[1024], nw[1024];
  snprintf(o, sizeof(o), "%.1000s", old_rel);
  snprintf(nw, sizeof(nw), "%.1000s", new_rel);
  while (!strncmp(o, "./", 2))
    memmove(o, o + 2, strlen(o + 2) + 1);
  while (!strncmp(nw, "./", 2))
    memmove(nw, nw + 2, strlen(nw + 2) + 1);
  int nf = 0, ne = 0;
  repath_walk(ctx, "", o, nw, &nf, &ne, report);
  if (nf)
    cst_buf_printf(report, "rewrote %d path%s in %d file%s toward %s\n", ne,
                   ne == 1 ? "" : "s", nf, nf == 1 ? "" : "s", nw);
  return nf;
}

/* --- syntax check ------------------------------------------------------- */

typedef struct {
  const char *const *argv; /* checker, file appended by the caller */
  const char *label;
} checker_t;

static const char *const CC_ARGV[] = {"cc", "-fsyntax-only", "-w", NULL};
static const char *const PY_ARGV[] = {
    "python3", "-c",
    "import ast,sys;ast.parse(open(sys.argv[1],encoding='utf-8',"
    "errors='replace').read(),sys.argv[1])",
    NULL};
static const char *const JS_ARGV[] = {"node", "--check", NULL};
static const char *const GO_ARGV[] = {"gofmt", "-e", NULL};
static const char *const RS_ARGV[] = {"rustc", "--edition", "2021",
                                      "--emit=metadata", "-o", "/dev/null",
                                      NULL};
static const char *const JAVA_ARGV[] = {"javac", "-proc:none", "-d", "/tmp",
                                        NULL};
static const char *const RB_ARGV[] = {"ruby", "-c", NULL};
static const char *const SH_ARGV[] = {"bash", "-n", NULL};
static const char *const PHP_ARGV[] = {"php", "-l", NULL};
static const char *const JSON_ARGV[] = {
    "python3", "-c",
    "import json,sys;json.load(open(sys.argv[1],encoding='utf-8'))", NULL};

static const char *const *checker_for(const char *rel) {
  lang_t l = lang_of(rel);
  const char *dot = strrchr(rel, '.');
  const char *e = dot ? dot + 1 : "";
  if (!strcmp(e, "json"))
    return JSON_ARGV;
  switch (l) {
  case LANG_C: return CC_ARGV;
  case LANG_PY: return PY_ARGV;
  case LANG_JS: return strcmp(e, "js") && strcmp(e, "mjs") && strcmp(e, "cjs")
                       ? NULL /* tsc needs a project config: fall back */
                       : JS_ARGV;
  case LANG_GO: return GO_ARGV;
  case LANG_RS: return RS_ARGV;
  case LANG_JAVA: return JAVA_ARGV;
  case LANG_RB: return RB_ARGV;
  case LANG_SH: return SH_ARGV;
  case LANG_PHP: return PHP_ARGV;
  default: return NULL;
  }
}

/* Last resort: brackets and quotes that do not close. Catches the edits that
 * break a tree even when no checker is installed for the language. */
static int balance(const char *s, size_t n, char *err, size_t err_sz) {
  long round = 0, curly = 0, square = 0;
  int line = 1;
  int q = 0;
  for (size_t i = 0; i < n; i++) {
    char ch = s[i];
    if (ch == '\n')
      line++;
    if (q) {
      if (ch == '\\')
        i++;
      else if (ch == q)
        q = 0;
      continue;
    }
    if (ch == '"' || ch == '\'') {
      q = ch;
      continue;
    }
    if (ch == '(') round++;
    else if (ch == ')') round--;
    else if (ch == '{') curly++;
    else if (ch == '}') curly--;
    else if (ch == '[') square++;
    else if (ch == ']') square--;
    if (round < 0 || curly < 0 || square < 0) {
      snprintf(err, err_sz, "line %d: unbalanced `%c`", line, ch);
      return 1;
    }
  }
  if (round || curly || square) {
    snprintf(err, err_sz, "unclosed %ld (`(`), %ld (`{`), %ld (`[`) at EOF",
             round, curly, square);
    return 1;
  }
  if (q) {
    snprintf(err, err_sz, "unterminated %c quote", q);
    return 1;
  }
  return 0;
}

/* Collects source files under `root` (workspace-relative, "" = root) that have
 * a checker or at least a known language, so syntax_check can walk a tree. */
static void collect(const cst_tool_ctx_t *ctx, const char *dir_rel,
                    const char *include, char rels[][1200], int *n, int max) {
  if (*n >= max)
    return;
  char full[2400];
  if (dir_rel[0])
    snprintf(full, sizeof(full), "%.1000s/%.1300s", ctx->workspace_root, dir_rel);
  else
    snprintf(full, sizeof(full), "%s", ctx->workspace_root);
  os_dir_t *d = os_dir_open(full);
  if (!d)
    return;
  const os_dirent_t *de;
  while ((de = os_dir_next(d)) != NULL) {
    const char *name = de->name;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
      continue;
    char child[1400], cfull[2400];
    if (dir_rel[0])
      snprintf(child, sizeof(child), "%.1199s/%.190s", dir_rel, name);
    else
      snprintf(child, sizeof(child), "%s", name);
    snprintf(cfull, sizeof(cfull), "%.1000s/%.1300s", ctx->workspace_root, child);
    os_stat_t st;
    if (os_lstat(cfull, &st) != 0)
      continue;
    if (st.is_link)
      continue;
    if (st.is_dir) {
      if (name[0] == '.' || dir_skip(name))
        continue;
      collect(ctx, child, include, rels, n, max);
      continue;
    }
    if (!st.is_reg || skip_ext(child))
      continue;
    if (include && include[0] && !glob_list_has(include, child))
      continue;
    if (lang_of(child) == LANG_OTHER && !strstr(child, ".json") &&
        !strstr(child, ".yaml") && !strstr(child, ".yml"))
      continue;
    snprintf(rels[*n], 1200, "%.1199s", child);
    (*n)++;
    if (*n >= max)
      break;
  }
  os_dir_close(d);
}

/* Check one file: compiler/AST front end when one is installed, else the
 * bracket balance fallback. 1 = failed, with `detail` filled in. */
static int check_one(const cst_tool_ctx_t *ctx, const char *rel, char *detail,
                     size_t detail_sz) {
  char full[2400];
  snprintf(full, sizeof(full), "%.1000s/%.1300s", ctx->workspace_root, rel);
  detail[0] = 0;
  const char *const *argv = checker_for(rel);
  if (!argv) {
    size_t len = 0;
    char *text = tool_slurp(full, &len, MAX_SCAN_BYTES);
    int bad = text && balance(text, len, detail, detail_sz) ? 1 : 0;
    free(text);
    return bad;
  }
  const char *argvv[8];
  int k = 0;
  while (argv[k] && k < 6) {
    argvv[k] = argv[k];
    k++;
  }
  argvv[k++] = full;
  argvv[k] = NULL;
  os_run_result_t res;
  memset(&res, 0, sizeof(res));
  int bad = 0;
  if (os_run_capture(ctx->workspace_root, argvv, 8192, &res) == 0 &&
      res.exit_code != 0) {
    bad = 1;
    snprintf(detail, detail_sz, "%.1200s", res.out ? res.out : "(no output)");
  }
  os_run_result_free(&res);
  return bad;
}

static int run_check(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c,
                     cst_tool_result_t *r) {
  const char *root = tool_arg(c, "path");
  const char *incl = tool_arg(c, "include");
  cst_buf_t out = {0};
  int checked = 0, failed = 0;

  /* One file: check just it. */
  char one[512] = {0};
  if (root && root[0]) {
    char full[2400];
    snprintf(full, sizeof(full), "%.1000s/%.1300s", ctx->workspace_root, root);
    os_stat_t st;
    if (os_lstat(full, &st) == 0 && st.is_reg)
      snprintf(one, sizeof(one), "%s", root);
  }

  static char rels[MAX_SCAN_FILES][1200];
  int n = 0;
  if (!one[0])
    collect(ctx, root && strcmp(root, ".") ? root : "", incl, rels, &n,
            MAX_SCAN_FILES);
  else
    snprintf(rels[n++], 1200, "%s", one);

  for (int i = 0; i < n && out.len < MAX_RESULT; i++) {
    const char *rel = rels[i];
    char detail[2048];
    checked++;
    if (check_one(ctx, rel, detail, sizeof(detail))) {
      failed++;
      cst_buf_printf(&out, "%s: FAIL\n", rel);
      cst_buf_append(&out, detail,
                     strlen(detail) > 1200 ? 1200 : strlen(detail));
      cst_buf_puts(&out, "\n");
    } else if (one[0]) {
      const char *const *argv = checker_for(rel);
      if (argv)
        cst_buf_printf(&out, "%s: ok (%s)\n", rel, argv[0]);
      else
        cst_buf_printf(&out,
                       "%s: ok (balance check, no checker installed)\n", rel);
    }
  }
  if (!checked) {
    cst_buf_free(&out);
    return tool_set_result(r, "no source files found to check", 0);
  }
  cst_buf_printf(&out, "checked %d file%s: %d ok, %d failed\n", checked,
                 checked == 1 ? "" : "s", checked - failed, failed);
  return tool_take_buf(r, &out, failed ? 1 : 0);
}

int cst_tool_syntax_check(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c,
                          cst_tool_result_t *r) {
  return run_check(ctx, c, r);
}
