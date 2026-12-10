/* Language servers: what does the machine's own compiler think of this file?
 *
 * The shape is one question, one child process:
 *
 *   spawn (clangd | gopls | pylsp | ...) with pipes on stdin/stdout
 *   initialize → initialized → textDocument/didOpen
 *   read until publishDiagnostics for that file / the answer to one request
 *   shutdown → exit → reap
 *
 * That costs a cold start per call (clangd ~1 s on a small project, more on a
 * first index) and buys three things a long-lived session would not, at this
 * size: no thread, no lifetime to own, and no way for a stuck server to
 * outlive the turn that asked. The timeout is enforced on every read.
 *
 * Nothing here installs or downloads a server. The tool exists only where the
 * user already has one, reports which one it would use, and returns the
 * server's own words (a compiler error is worth more than a paraphrase).
 *
 * Off switch: HERMIT_LSP=0 disables the automatic post-edit diagnostics; the
 * `lsp` tool itself keeps working when called (an explicit request is not an
 * automatic cost).
 */
#define _POSIX_C_SOURCE 200809L

#include "cst_lsp.h"

#include "cJSON.h"
#include "cst_util.h"
#include "os_compat.h"

#include <ctype.h>
#include <stdio.h>
#ifdef _WIN32
#include <io.h> /* _close: mcp.c does the same for its stderr log */
#define close _close
#else
#include <unistd.h>
#endif
#include <stdlib.h>
#include <string.h>

#define LSP_MAX_BODY (8u << 20)
#define LSP_MAX_SOURCE (2u << 20)
#define LSP_DEFAULT_TIMEOUT_MS 15000

/* One entry per language, not per extension: the extension table maps onto
 * these, and the server is chosen from the language. */
typedef struct {
  const char *lang;    /* the LSP languageId */
  const char *cmd;     /* argv[0], looked up on PATH */
  const char *args[4]; /* extra argv, NULL-terminated */
} lsp_lang_t;

static const lsp_lang_t LANGS[] = {
    {"c", "clangd", {NULL}},
    {"cpp", "clangd", {NULL}},
    {"objective-c", "clangd", {NULL}},
    {"python", "pylsp", {NULL}},
    {"go", "gopls", {NULL}},
    {"rust", "rust-analyzer", {NULL}},
    {"typescript", "typescript-language-server", {"--stdio", NULL}},
    {"javascript", "typescript-language-server", {"--stdio", NULL}},
    {"lua", "lua-language-server", {NULL}},
    {"shellscript", "bash-language-server", {"start", NULL}},
    {"cmake", "cmake-language-server", {NULL}},
};
#define NLANGS ((int)(sizeof(LANGS) / sizeof(LANGS[0])))

static const struct {
  const char *ext;
  const char *lang;
} EXT[] = {
    {"c", "c"},           {"h", "c"},
    {"cc", "cpp"},        {"cpp", "cpp"},
    {"cxx", "cpp"},       {"c++", "cpp"},
    {"hpp", "cpp"},       {"hh", "cpp"},
    {"hxx", "cpp"},       {"ipp", "cpp"},
    {"m", "objective-c"}, {"mm", "objective-c"},
    {"py", "python"},     {"pyi", "python"},
    {"go", "go"},         {"rs", "rust"},
    {"ts", "typescript"}, {"tsx", "typescript"},
    {"mts", "typescript"},{"cts", "typescript"},
    {"js", "javascript"}, {"jsx", "javascript"},
    {"mjs", "javascript"},{"cjs", "javascript"},
    {"lua", "lua"},       {"sh", "shellscript"},
    {"bash", "shellscript"},
    {"cmake", "cmake"},
};
#define NEXT ((int)(sizeof(EXT) / sizeof(EXT[0])))

static const char *const_lang_id(const char *lang) {
  for (int i = 0; i < NLANGS; i++)
    if (strcmp(LANGS[i].lang, lang) == 0)
      return LANGS[i].lang;
  return NULL;
}

static const lsp_lang_t *find_lang(const char *lang) {
  if (!lang)
    return NULL;
  for (int i = 0; i < NLANGS; i++)
    if (strcmp(LANGS[i].lang, lang) == 0)
      return &LANGS[i];
  return NULL;
}

/* Extension of the last path component, or NULL. */
static const char *ext_of(const char *path) {
  const char *base = path, *dot = NULL;
  for (const char *p = path; *p; p++) {
    if (*p == '/' || *p == '\\')
      base = p + 1, dot = NULL;
    else if (*p == '.')
      dot = p;
  }
  return (dot && dot > base && dot[1]) ? dot + 1 : NULL;
}

static int on_path(const char *cmd) {
  if (!cmd || !cmd[0])
    return 0;
  if (strchr(cmd, '/') || strchr(cmd, '\\'))
    return os_stat(cmd, &(os_stat_t){0}) == 0;
  const char *env = getenv("PATH");
  if (!env || !env[0])
    return 0;
  char dir[OS_PATH_MAX], full[OS_PATH_MAX + 16];
  size_t dl = 0;
  for (const char *p = env;; p++) {
    if (*p == ':' || *p == 0) {
      if (dl > 0) {
        dir[dl] = 0;
#ifdef _WIN32
        /* Room for ".exe" past the longest directory: the truncation warning
         * this used to raise was the difference between building and not. */
        snprintf(full, sizeof(full), "%s\\%s.exe", dir, cmd);
        if (os_stat(full, &(os_stat_t){0}) == 0)
          return 1;
#endif
        if (os_path_join(full, sizeof(full), dir, cmd) == 0 &&
            os_stat(full, &(os_stat_t){0}) == 0)
          return 1;
      }
      dl = 0;
      if (*p == 0)
        break;
      continue;
    }
    if (dl + 1 < sizeof(dir))
      dir[dl++] = *p;
  }
  return 0;
}

/* HERMIT_LSP_CMD forces one command for every language: a full command line,
 * split on spaces. The tests use it to point at a script that speaks LSP. */
static int forced_argv(char *store, size_t store_sz, const char *argv[8]) {
  const char *env = hermit_getenv("LSP_CMD");
  if (!env || !env[0])
    return 0;
  snprintf(store, store_sz, "%s", env);
  int n = 0;
  char *p = store;
  while (*p && n < 7) {
    while (*p == ' ' || *p == '\t')
      p++;
    if (!*p)
      break;
    argv[n++] = p;
    while (*p && *p != ' ' && *p != '\t')
      p++;
    if (*p)
      *p++ = 0;
  }
  argv[n] = NULL;
  return n > 0;
}

int cst_lsp_server_for(const char *path, char *cmd, size_t cmd_sz, char *lang,
                       size_t lang_sz, char *why, size_t why_sz) {
  if (cmd && cmd_sz)
    cmd[0] = 0;
  if (lang && lang_sz)
    lang[0] = 0;
  if (why && why_sz)
    why[0] = 0;
  if (!path || !path[0]) {
    snprintf(why, why_sz, "no file given");
    return -1;
  }
  const char *ext = ext_of(path);
  if (!ext) {
    snprintf(why, why_sz, "%s has no extension, so no language is known",
             path);
    return -1;
  }
  const char *want = NULL;
  for (int i = 0; i < NEXT; i++)
    if (strcmp(EXT[i].ext, ext) == 0) {
      want = EXT[i].lang;
      break;
    }
  if (!want) {
    snprintf(why, why_sz, "no language server for .%s files", ext);
    return -1;
  }
  if (lang && lang_sz)
    snprintf(lang, lang_sz, "%s", const_lang_id(want));
  const lsp_lang_t *l = find_lang(want);
  {
    char store[256];
    const char *forced[8];
    if (forced_argv(store, sizeof(store), forced)) {
      if (cmd && cmd_sz)
        snprintf(cmd, cmd_sz, "%s", forced[0]);
      return 0;
    }
  }
  if (!on_path(l->cmd)) {
    snprintf(why, why_sz, "%s is not installed (it serves .%s files)", l->cmd,
             ext);
    return -1;
  }
  if (cmd && cmd_sz)
    snprintf(cmd, cmd_sz, "%s", l->cmd);
  return 0;
}

int cst_lsp_any_server(void) {
  char store[256];
  const char *argv[8];
  if (forced_argv(store, sizeof(store), argv))
    return 1;
  for (int i = 0; i < NLANGS; i++)
    if (on_path(LANGS[i].cmd))
      return 1;
  return 0;
}

size_t cst_lsp_servers(char *out, size_t out_sz) {
  if (!out || out_sz == 0)
    return 0;
  out[0] = 0;
  cst_buf_t b = {0};
  for (int i = 0; i < NLANGS; i++)
    if (on_path(LANGS[i].cmd))
      cst_buf_printf(&b, "%s %s\n", LANGS[i].lang, LANGS[i].cmd);
  if (!b.buf) {
    cst_buf_free(&b);
    return 0;
  }
  snprintf(out, out_sz, "%s", b.buf);
  size_t n = strlen(out);
  cst_buf_free(&b);
  return n;
}

int cst_lsp_available(char *why, size_t why_sz) {
  if (cst_lsp_any_server()) {
    if (why && why_sz)
      why[0] = 0;
    return 0;
  }
  if (why && why_sz)
    snprintf(why, why_sz,
             "no language server on PATH (clangd, gopls, pylsp, "
             "rust-analyzer, typescript-language-server, ...)");
  return -1;
}

/* ---------- framing ---------- */

static int write_framed(os_proc_t *p, const char *json, size_t n) {
  char hdr[64];
  int hn = snprintf(hdr, sizeof(hdr), "Content-Length: %zu\r\n\r\n", n);
  if (hn <= 0 || (size_t)hn >= sizeof(hdr))
    return -1;
  if (os_proc_write(p, hdr, (size_t)hn) != 0)
    return -1;
  return os_proc_write(p, json, n);
}

static int send_json(os_proc_t *p, cJSON *msg) {
  char *txt = cJSON_PrintUnformatted(msg);
  if (!txt)
    return -1;
  int rc = write_framed(p, txt, strlen(txt));
  free(txt);
  return rc;
}

/* Content-Length from the header block [s, s+len). -1 when absent. */
static long content_length(const char *s, size_t len) {
  const char *end = s + len;
  for (const char *p = s; p + 15 <= end; p++) {
    if ((p == s || p[-1] == '\n') &&
        (strncmp(p, "Content-Length:", 15) == 0 ||
         strncmp(p, "content-length:", 15) == 0)) {
      p += 15;
      while (p < end && (*p == ' ' || *p == '\t'))
        p++;
      long v = 0;
      while (p < end && isdigit((unsigned char)*p)) {
        v = v * 10 + (*p - '0');
        if (v > (long)LSP_MAX_BODY)
          return -1;
        p++;
      }
      return v;
    }
  }
  return -1;
}

/* Next complete message, or NULL on timeout / EOF / a protocol error. */
static cJSON *read_framed(os_proc_t *p, cst_buf_t *in, int timeout_ms) {
  double deadline = os_now_ms() + timeout_ms;
  for (;;) {
    if (in->buf) {
      char *sep = strstr(in->buf, "\r\n\r\n");
      if (sep) {
        size_t hlen = (size_t)(sep - in->buf);
        long clen = content_length(in->buf, hlen);
        if (clen < 0) {
          /* Garbage before the body: drop the header and try again, so one
           * stray log line on stdout cannot poison the session. */
          size_t drop = hlen + 4;
          memmove(in->buf, in->buf + drop, in->len - drop);
          in->len -= drop;
          in->buf[in->len] = 0;
          continue;
        }
        if (in->len >= hlen + 4 + (size_t)clen) {
          cJSON *j = cJSON_ParseWithLength(in->buf + hlen + 4, (size_t)clen);
          size_t drop = hlen + 4 + (size_t)clen;
          memmove(in->buf, in->buf + drop, in->len - drop);
          in->len -= drop;
          in->buf[in->len] = 0;
          if (!j) {
            /* A body that is not JSON is not ours to interpret; keep going
             * with whatever follows rather than failing the whole ask. */
            continue;
          }
          return j;
        }
      }
    }
    int left = (int)(deadline - os_now_ms());
    if (left <= 0)
      return NULL;
    char tmp[4096];
    long n = os_proc_read(p, tmp, sizeof(tmp), left);
    if (n == -2) /* timed out */
      return NULL;
    if (n <= 0)
      return NULL;
    if (cst_buf_append(in, tmp, (size_t)n) != 0)
      return NULL;
    if (in->len > LSP_MAX_BODY + 4096)
      return NULL;
  }
}

/* ---------- URIs ---------- */

/* file:// URI for an absolute path: the unreserved set plus '/' stays, every
 * other byte is percent-encoded (a space in a path is common enough). */
static void uri_for(const char *abs, char *out, size_t out_sz) {
  static const char hex[] = "0123456789ABCDEF";
  cst_buf_t b = {0};
  cst_buf_puts(&b, "file://");
#ifdef _WIN32
  cst_buf_puts(&b, "/");
#endif
  for (const unsigned char *p = (const unsigned char *)abs; *p; p++) {
    unsigned char c = *p;
    if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' ||
        c == '~' || c == ':') {
      cst_buf_append(&b, (const char *)&c, 1);
    } else {
      char enc[3] = {'%', hex[c >> 4], hex[c & 15]};
      cst_buf_append(&b, enc, 3);
    }
  }
  snprintf(out, out_sz, "%s", b.buf ? b.buf : "file://");
  cst_buf_free(&b);
}

static void uri_to_path(const char *uri, char *out, size_t out_sz) {
  out[0] = 0;
  const char *p = uri;
  if (strncmp(p, "file://", 7) == 0)
    p += 7;
#ifdef _WIN32
  if (*p == '/')
    p++;
#endif
  size_t o = 0;
  for (; *p && o + 1 < out_sz; p++) {
    if (*p == '%' && isxdigit((unsigned char)p[1]) &&
        isxdigit((unsigned char)p[2])) {
      char h[3] = {p[1], p[2], 0};
      out[o++] = (char)strtol(h, NULL, 16);
      p += 2;
    } else {
      out[o++] = *p;
    }
  }
  out[o] = 0;
}

/* ---------- one session ---------- */

typedef struct {
  os_proc_t proc;
  cst_buf_t in;
  int next_id;
  char err_log[OS_PATH_MAX];
  char root_uri[OS_PATH_MAX + 16];
} lsp_t;

static cJSON *rpc_request(lsp_t *s, const char *method, cJSON *params,
                          int *id_out) {
  int id = ++s->next_id;
  cJSON *m = cJSON_CreateObject();
  cJSON_AddStringToObject(m, "jsonrpc", "2.0");
  cJSON_AddNumberToObject(m, "id", id);
  cJSON_AddStringToObject(m, "method", method);
  if (params)
    cJSON_AddItemToObject(m, "params", params);
  int rc = send_json(&s->proc, m);
  cJSON_Delete(m);
  if (rc != 0)
    return NULL;
  if (id_out)
    *id_out = id;
  return (cJSON *)1; /* sentinel: the caller reads its answer */
}

static int rpc_notify(lsp_t *s, const char *method, cJSON *params) {
  cJSON *m = cJSON_CreateObject();
  cJSON_AddStringToObject(m, "jsonrpc", "2.0");
  cJSON_AddStringToObject(m, "method", method);
  if (params)
    cJSON_AddItemToObject(m, "params", params);
  int rc = send_json(&s->proc, m);
  cJSON_Delete(m);
  return rc;
}

/* Read messages until one carries `id` (a response), collecting the latest
 * publishDiagnostics for `uri` into *diags when asked. Returns the response,
 * or NULL on timeout / EOF. */
static cJSON *await(lsp_t *s, int id, const char *uri, int timeout_ms,
                    cJSON **diags) {
  double deadline = os_now_ms() + timeout_ms;
  for (;;) {
    int left = (int)(deadline - os_now_ms());
    if (left <= 0)
      return NULL;
    cJSON *m = read_framed(&s->proc, &s->in, left);
    if (!m)
      return NULL;
    const cJSON *mid = cJSON_GetObjectItemCaseSensitive(m, "id");
    if (mid && cJSON_IsNumber(mid) && (int)mid->valuedouble == id)
      return m;
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(m, "method");
    if (method && cJSON_IsString(method) && uri && diags &&
        strcmp(method->valuestring, "textDocument/publishDiagnostics") == 0) {
      const cJSON *params = cJSON_GetObjectItemCaseSensitive(m, "params");
      const cJSON *u = cJSON_GetObjectItemCaseSensitive(params, "uri");
      if (cJSON_IsString(u) && strcmp(u->valuestring, uri) == 0) {
        cJSON_Delete(*diags);
        *diags = cJSON_Duplicate(params, 1);
      }
    }
    cJSON_Delete(m);
  }
}

static void kill_session(lsp_t *s) {
  if (!s)
    return;
  os_proc_kill(&s->proc);
  cst_buf_free(&s->in);
}

/* Last non-empty line of the server's stderr, for a failure message. */
static void stderr_tail(const lsp_t *s, char *out, size_t sz) {
  out[0] = 0;
  if (!s->err_log[0])
    return;
  FILE *f = fopen(s->err_log, "rb");
  if (!f)
    return;
  char line[240], last[240] = "";
  while (fgets(line, sizeof(line), f)) {
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
      line[--n] = 0;
    if (n)
      snprintf(last, sizeof(last), "%s", line);
  }
  fclose(f);
  snprintf(out, sz, "%s", last);
}

/* ---------- formatting ---------- */

static const char *sev_name(int sev) {
  switch (sev) {
  case 1:
    return "error";
  case 2:
    return "warning";
  case 3:
    return "info";
  case 4:
    return "hint";
  default:
    return "diagnostic";
  }
}

static void note(cst_buf_t *b, const char *text) {
  cst_buf_puts(b, text);
}

/* "  3:5  error: expected ';'  [clang]" — LSP lines/characters are 0-based. */
static void fmt_diagnostics(cst_buf_t *b, const char *rel, const cJSON *params,
                            int *count_out) {
  const cJSON *d = cJSON_GetObjectItemCaseSensitive(params, "diagnostics");
  int n = 0;
  const cJSON *it = NULL;
  cJSON_ArrayForEach(it, d) {
    const cJSON *rng = cJSON_GetObjectItemCaseSensitive(it, "range");
    const cJSON *start = cJSON_GetObjectItemCaseSensitive(rng, "start");
    long line = (long)cJSON_GetNumberValue(
        cJSON_GetObjectItemCaseSensitive(start, "line"));
    long col = (long)cJSON_GetNumberValue(
        cJSON_GetObjectItemCaseSensitive(start, "character"));
    const cJSON *sev = cJSON_GetObjectItemCaseSensitive(it, "severity");
    const cJSON *msg = cJSON_GetObjectItemCaseSensitive(it, "message");
    const cJSON *src = cJSON_GetObjectItemCaseSensitive(it, "source");
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(it, "code");
    if (!cJSON_IsString(msg))
      continue;
    cst_buf_printf(b, "  %s:%ld:%ld: %s: %s", rel, line + 1, col + 1,
                   sev_name(cJSON_IsNumber(sev) ? (int)sev->valuedouble : 0),
                   msg->valuestring);
    if (cJSON_IsString(src) && src->valuestring[0])
      cst_buf_printf(b, "  [%s%s%s]", src->valuestring,
                     cJSON_IsString(code) ? " " : "",
                     cJSON_IsString(code) ? code->valuestring : "");
    cst_buf_puts(b, "\n");
    n++;
  }
  if (count_out)
    *count_out = n;
}

static void fmt_hover(cst_buf_t *b, const cJSON *result, const char *rel) {
  const cJSON *contents = cJSON_GetObjectItemCaseSensitive(result, "contents");
  (void)rel;
  if (cJSON_IsString(contents)) {
    note(b, contents->valuestring);
    return;
  }
  if (cJSON_IsObject(contents)) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(contents, "value");
    if (cJSON_IsString(v))
      note(b, v->valuestring);
    return;
  }
  const cJSON *part = NULL;
  cJSON_ArrayForEach(part, contents) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(part, "value");
    if (cJSON_IsString(v)) {
      note(b, v->valuestring);
      cst_buf_puts(b, "\n");
    }
  }
}

/* A Location | Location[] | LocationLink[] from definition. */
static void fmt_locations(cst_buf_t *b, const cJSON *result, int *count) {
  int n = 0;
  const cJSON *it = NULL;
  if (cJSON_IsObject(result)) {
    char path[OS_PATH_MAX];
    const cJSON *uri = cJSON_GetObjectItemCaseSensitive(result, "uri");
    const cJSON *rng = cJSON_GetObjectItemCaseSensitive(result, "range");
    if (!cJSON_IsObject(rng))
      rng = cJSON_GetObjectItemCaseSensitive(result, "targetRange");
    const cJSON *start = cJSON_GetObjectItemCaseSensitive(rng, "start");
    if (cJSON_IsString(uri)) {
      uri_to_path(uri->valuestring, path, sizeof(path));
      cst_buf_printf(b, "  %s:%ld:%ld\n", path,
                     (long)cJSON_GetNumberValue(
                         cJSON_GetObjectItemCaseSensitive(start, "line")) +
                         1,
                     (long)cJSON_GetNumberValue(
                         cJSON_GetObjectItemCaseSensitive(start, "character")) +
                         1);
      n++;
    }
  }
  cJSON_ArrayForEach(it, result) {
    char path[OS_PATH_MAX];
    const cJSON *uri = cJSON_GetObjectItemCaseSensitive(it, "uri");
    const cJSON *rng = cJSON_GetObjectItemCaseSensitive(it, "range");
    if (!cJSON_IsObject(rng))
      rng = cJSON_GetObjectItemCaseSensitive(it, "targetRange");
    const cJSON *start = cJSON_GetObjectItemCaseSensitive(rng, "start");
    if (!cJSON_IsString(uri) || !cJSON_IsObject(start))
      continue;
    uri_to_path(uri->valuestring, path, sizeof(path));
    cst_buf_printf(b, "  %s:%ld:%ld\n", path,
                   (long)cJSON_GetNumberValue(
                       cJSON_GetObjectItemCaseSensitive(start, "line")) +
                       1,
                   (long)cJSON_GetNumberValue(
                       cJSON_GetObjectItemCaseSensitive(start, "character")) +
                       1);
    n++;
  }
  if (count)
    *count = n;
}

static const char *sym_kind(int k) {
  static const char *names[] = {
      "file",      "module",    "namespace", "package",     "class",
      "method",    "property",  "field",     "constructor", "enum",
      "interface", "function",  "variable",  "constant",    "string",
      "number",    "boolean",   "array",     "object",      "key",
      "null",      "enum-member", "struct", "event",       "operator",
      "type-param"};
  return (k >= 1 && k <= (int)(sizeof(names) / sizeof(names[0]))) ? names[k - 1]
                                                                 : "symbol";
}

static void fmt_symbols(cst_buf_t *b, const cJSON *arr, int depth, int *count) {
  const cJSON *it = NULL;
  cJSON_ArrayForEach(it, arr) {
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(it, "name");
    const cJSON *kind = cJSON_GetObjectItemCaseSensitive(it, "kind");
    const cJSON *rng = cJSON_GetObjectItemCaseSensitive(it, "range");
    if (!cJSON_IsObject(rng)) {
      const cJSON *loc = cJSON_GetObjectItemCaseSensitive(it, "location");
      rng = cJSON_GetObjectItemCaseSensitive(loc, "range");
    }
    const cJSON *start = cJSON_GetObjectItemCaseSensitive(rng, "start");
    if (cJSON_IsString(name)) {
      cst_buf_printf(b, "%*s%s (%s) line %ld\n", depth * 2, "",
                     name->valuestring,
                     sym_kind(cJSON_IsNumber(kind) ? (int)kind->valuedouble : 0),
                     (long)cJSON_GetNumberValue(
                         cJSON_GetObjectItemCaseSensitive(start, "line")) +
                         1);
      if (count)
        (*count)++;
    }
    const cJSON *kids = cJSON_GetObjectItemCaseSensitive(it, "children");
    if (cJSON_IsArray(kids))
      fmt_symbols(b, kids, depth + 1, count);
  }
}

/* ---------- the ask ---------- */

static int read_source(const char *abs, char **text, size_t *len, char *err,
                       size_t esz) {
  FILE *f = fopen(abs, "rb");
  if (!f) {
    snprintf(err, esz, "cannot read %s", abs);
    return -1;
  }
  cst_buf_t b = {0};
  char chunk[8192];
  size_t n;
  while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
    if (b.len + n > LSP_MAX_SOURCE) {
      fclose(f);
      cst_buf_free(&b);
      snprintf(err, esz, "%s is larger than %u bytes", abs, LSP_MAX_SOURCE);
      return -1;
    }
    if (cst_buf_append(&b, chunk, n) != 0) {
      fclose(f);
      cst_buf_free(&b);
      snprintf(err, esz, "out of memory reading %s", abs);
      return -1;
    }
  }
  int bad = ferror(f);
  fclose(f);
  if (bad) {
    cst_buf_free(&b);
    snprintf(err, esz, "cannot read %s", abs);
    return -1;
  }
  *len = b.len;
  *text = b.buf ? b.buf : strdup("");
  if (!*text) {
    cst_buf_free(&b);
    snprintf(err, esz, "out of memory");
    return -1;
  }
  return 0;
}

static void build_argv(const lsp_lang_t *l, char *store, size_t store_sz,
                       const char *argv[8]) {
  const char *forced[8];
  /* Clear the whole array first: a forced command line may be shorter than
   * the one before it, and execvp() reaches for every entry up to the NULL
   * terminator — a stale pointer there is an EFAULT in the child. */
  for (int i = 0; i < 8; i++)
    argv[i] = NULL;
  if (forced_argv(store, store_sz, forced)) {
    for (int i = 0; forced[i] && i < 7; i++)
      argv[i] = forced[i];
    return;
  }
  (void)l;
  argv[0] = l->cmd;
  int n = 1;
  for (int i = 0; l->args[i] && n < 7; i++)
    argv[n++] = l->args[i];
  argv[n] = NULL;
}

static int abs_path(const char *workspace, const char *path, char *out,
                    size_t out_sz) {
  if (path[0] == '/' || (path[0] && path[1] == ':'))
    snprintf(out, out_sz, "%s", path);
  else if (workspace && workspace[0])
    snprintf(out, out_sz, "%s/%s", workspace, path);
  else
    snprintf(out, out_sz, "%s", path);
  return 0;
}

int cst_lsp_ask(const char *workspace, const char *path, cst_lsp_action_t act,
                int line, int column, int timeout_ms, char **out,
                size_t *out_len, char *err, size_t err_sz) {
  if (out)
    *out = NULL;
  if (out_len)
    *out_len = 0;
  if (err && err_sz)
    err[0] = 0;
  if (!path || !path[0]) {
    snprintf(err, err_sz, "no file given");
    return -1;
  }
  char cmd[128], lang[64], why[220];
  const lsp_lang_t *l = NULL;
  char store[512];
  const char *argv[8];
  int forced = 0;
  {
    const char *env = hermit_getenv("LSP_CMD");
    forced = env && env[0];
  }
  if (forced) {
    snprintf(lang, sizeof(lang), "%s", const_lang_id("c"));
    const char *ext = ext_of(path);
    for (int i = 0; i < NEXT && ext; i++)
      if (strcmp(EXT[i].ext, ext) == 0) {
        snprintf(lang, sizeof(lang), "%s", EXT[i].lang);
        break;
      }
    snprintf(cmd, sizeof(cmd), "%s", "(HERMIT_LSP_CMD)");
  } else {
    if (cst_lsp_server_for(path, cmd, sizeof(cmd), lang, sizeof(lang), why,
                           sizeof(why)) != 0) {
      snprintf(err, err_sz, "%s", why);
      return -1;
    }
    l = find_lang(lang);
  }
  if (timeout_ms <= 0) {
    const char *env = hermit_getenv("LSP_TIMEOUT_MS");
    long v = env && env[0] ? strtol(env, NULL, 10) : 0;
    timeout_ms = v > 0 ? (int)v : LSP_DEFAULT_TIMEOUT_MS;
  }

  char abs[OS_PATH_MAX];
  abs_path(workspace, path, abs, sizeof(abs));
  char uri[OS_PATH_MAX + 32];
  uri_for(abs, uri, sizeof(uri));

  lsp_t s;
  memset(&s, 0, sizeof(s));
  int fd = os_mkstemp(s.err_log, sizeof(s.err_log), "cst-lsp-");
  if (fd >= 0)
    close(fd);
  else
    s.err_log[0] = 0;

  build_argv(l, store, sizeof(store), argv);
  (void)l; /* argv already carries it */
  if (os_proc_spawn(workspace && workspace[0] ? workspace : NULL, argv, NULL,
                    s.err_log[0] ? s.err_log : NULL, &s.proc) != 0) {
    snprintf(err, err_sz, "cannot start %s", argv[0]);
    return -1;
  }

  char root[OS_PATH_MAX];
  snprintf(root, sizeof(root), "%s", workspace && workspace[0] ? workspace : "");
  uri_for(root, s.root_uri, sizeof(s.root_uri));

  /* initialize */
  cJSON *p = cJSON_CreateObject();
  cJSON_AddNumberToObject(p, "processId", 0);
  if (root[0])
    cJSON_AddStringToObject(p, "rootUri", s.root_uri);
  cJSON_AddItemToObject(p, "capabilities", cJSON_CreateObject());
  cJSON *ci = cJSON_AddObjectToObject(p, "clientInfo");
  cJSON_AddStringToObject(ci, "name", "hermit");
  int id = 0;
  if (!rpc_request(&s, "initialize", p, &id)) {
    snprintf(err, err_sz, "cannot write to %s", cmd);
    kill_session(&s);
    return -1;
  }
  cJSON *resp = await(&s, id, NULL, timeout_ms, NULL);
  if (!resp) {
    char tail[200];
    stderr_tail(&s, tail, sizeof(tail));
    snprintf(err, err_sz, "%s did not answer initialize%s%s", cmd,
             tail[0] ? ": " : "", tail);
    kill_session(&s);
    return -1;
  }
  const cJSON *e = cJSON_GetObjectItemCaseSensitive(resp, "error");
  if (e && cJSON_IsObject(e)) {
    const cJSON *m = cJSON_GetObjectItemCaseSensitive(e, "message");
    snprintf(err, err_sz, "%s refused initialize: %s", cmd,
             cJSON_IsString(m) ? m->valuestring : "unknown error");
    cJSON_Delete(resp);
    kill_session(&s);
    return -1;
  }
  cJSON_Delete(resp);
  rpc_notify(&s, "initialized", cJSON_CreateObject());

  /* didOpen with the file's own bytes */
  char *text = NULL;
  size_t tlen = 0;
  if (read_source(abs, &text, &tlen, err, err_sz) != 0) {
    kill_session(&s);
    return -1;
  }
  p = cJSON_CreateObject();
  cJSON *td = cJSON_AddObjectToObject(p, "textDocument");
  cJSON_AddStringToObject(td, "uri", uri);
  cJSON_AddStringToObject(td, "languageId", lang);
  cJSON_AddNumberToObject(td, "version", 1);
  cJSON_AddStringToObject(td, "text", text);
  free(text);
  rpc_notify(&s, "textDocument/didOpen", p);

  cst_buf_t rep = {0};
  int rc = -1;
  cJSON *diags = NULL;

  if (act == CST_LSP_DIAGNOSTICS) {
    /* Server-initiated: wait for publishDiagnostics for this URI. Servers
     * that index first send server-status notifications; await() skips
     * them. A timeout here is not an error the caller must handle
     * differently from "no diagnostics yet" only when the file is clean, so
     * the two are told apart by whether anything arrived at all. */
    double deadline = os_now_ms() + timeout_ms;
    int got = 0;
    for (;;) {
      int left = (int)(deadline - os_now_ms());
      if (left <= 0)
        break;
      cJSON *m = read_framed(&s.proc, &s.in, left);
      if (!m)
        break;
      const cJSON *method = cJSON_GetObjectItemCaseSensitive(m, "method");
      if (method && cJSON_IsString(method) &&
          strcmp(method->valuestring, "textDocument/publishDiagnostics") ==
              0) {
        const cJSON *params = cJSON_GetObjectItemCaseSensitive(m, "params");
        const cJSON *u = cJSON_GetObjectItemCaseSensitive(params, "uri");
        if (cJSON_IsString(u) && strcmp(u->valuestring, uri) == 0) {
          cJSON_Delete(diags);
          diags = cJSON_Duplicate(params, 1);
          got = 1;
          break;
        }
      }
      cJSON_Delete(m);
    }
    int n = 0;
    if (got)
      fmt_diagnostics(&rep, path, diags, &n);
    if (!got) {
      char tail[200];
      stderr_tail(&s, tail, sizeof(tail));
      snprintf(err, err_sz, "%s did not publish diagnostics for %s in %d ms%s%s",
               cmd, path, timeout_ms, tail[0] ? ": " : "", tail);
      cJSON_Delete(diags);
      kill_session(&s);
      return -1;
    }
    /* The summary goes first: a reader (and the model) sees "3 diagnostics"
     * before the list, and the list stays greppable on its own. */
    cst_buf_t out = {0};
    if (n == 0)
      cst_buf_printf(&out, "%s: no diagnostics\n", path);
    else
      cst_buf_printf(&out, "%s: %d diagnostic%s\n", path, n,
                     n == 1 ? "" : "s");
    if (rep.len)
      cst_buf_append(&out, rep.buf, rep.len);
    cst_buf_free(&rep);
    rep = out;
    rc = 0;
  } else {
    cJSON *params = cJSON_CreateObject();
    cJSON *t = cJSON_AddObjectToObject(params, "textDocument");
    cJSON_AddStringToObject(t, "uri", uri);
    if (act == CST_LSP_HOVER || act == CST_LSP_DEFINITION) {
      cJSON *pos = cJSON_AddObjectToObject(params, "position");
      cJSON_AddNumberToObject(pos, "line", line > 0 ? line - 1 : 0);
      cJSON_AddNumberToObject(pos, "character", column > 0 ? column - 1 : 0);
    }
    const char *method =
        act == CST_LSP_HOVER        ? "textDocument/hover"
        : act == CST_LSP_DEFINITION ? "textDocument/definition"
                                    : "textDocument/documentSymbol";
    int rid = 0;
    if (!rpc_request(&s, method, params, &rid)) {
      snprintf(err, err_sz, "cannot write to %s", cmd);
      kill_session(&s);
      return -1;
    }
    cJSON *r = await(&s, rid, uri, timeout_ms, NULL);
    if (!r) {
      char tail[200];
      stderr_tail(&s, tail, sizeof(tail));
      snprintf(err, err_sz, "%s did not answer %s in %d ms%s%s", cmd, method,
               timeout_ms, tail[0] ? ": " : "", tail);
      kill_session(&s);
      return -1;
    }
    const cJSON *er = cJSON_GetObjectItemCaseSensitive(r, "error");
    const cJSON *result = cJSON_GetObjectItemCaseSensitive(r, "result");
    if (er && cJSON_IsObject(er)) {
      const cJSON *m = cJSON_GetObjectItemCaseSensitive(er, "message");
      snprintf(err, err_sz, "%s: %s", cmd,
               cJSON_IsString(m) ? m->valuestring : "request failed");
      cJSON_Delete(r);
      kill_session(&s);
      return -1;
    }
    if (!result || cJSON_IsNull(result)) {
      snprintf(err, err_sz, "%s has nothing there", cmd);
      cJSON_Delete(r);
      kill_session(&s);
      return -1;
    }
    if (act == CST_LSP_HOVER) {
      fmt_hover(&rep, result, path);
      if (rep.len == 0)
        cst_buf_puts(&rep, "(empty hover)\n");
    } else if (act == CST_LSP_DEFINITION) {
      int n = 0;
      fmt_locations(&rep, result, &n);
      if (n == 0)
        cst_buf_puts(&rep, "no definition found\n");
    } else {
      int n = 0;
      fmt_symbols(&rep, cJSON_IsArray(result) ? result : NULL, 0, &n);
      if (n == 0)
        cst_buf_puts(&rep, "no symbols\n");
    }
    cJSON_Delete(r);
    rc = 0;
  }

  /* shutdown is a request with its own answer; exit is a notification. The
   * child may already be gone, which is fine. */
  int sid = 0;
  if (rpc_request(&s, "shutdown", NULL, &sid)) {
    cJSON *r = await(&s, sid, NULL, 1000, NULL);
    cJSON_Delete(r);
  }
  rpc_notify(&s, "exit", NULL);
  kill_session(&s);

  if (rc == 0) {
    *out = cst_buf_steal(&rep);
    if (out_len)
      *out_len = strlen(*out);
  } else {
    cst_buf_free(&rep);
  }
  return rc;
}

int cst_lsp_annotate(const char *workspace, const char *path, int timeout_ms,
                     char **out, size_t *out_len) {
  if (out)
    *out = NULL;
  if (out_len)
    *out_len = 0;
  const char *off = hermit_getenv("LSP");
  if (off && off[0] == '0')
    return -1;
  char cmd[128], lang[64], why[220];
  if (cst_lsp_server_for(path, cmd, sizeof(cmd), lang, sizeof(lang), why,
                         sizeof(why)) != 0)
    return -1;
  if (timeout_ms <= 0)
    timeout_ms = 4000;
  char *text = NULL;
  size_t n = 0;
  char err[220];
  if (cst_lsp_ask(workspace, path, CST_LSP_DIAGNOSTICS, 0, 0, timeout_ms,
                  &text, &n, err, sizeof(err)) != 0) {
    /* A server that is slow or silent must not fail the edit that was just
     * made: say one line and let the caller decide to keep it. */
    cst_buf_t b = {0};
    cst_buf_printf(&b, "\nlsp (%s): %s\n", cmd, err);
    *out = cst_buf_steal(&b);
    if (out_len)
      *out_len = strlen(*out);
    return 0;
  }
  cst_buf_t b = {0};
  cst_buf_printf(&b, "\nlsp (%s): %s", cmd, text);
  free(text);
  *out = cst_buf_steal(&b);
  if (out_len)
    *out_len = strlen(*out);
  return 0;
}
