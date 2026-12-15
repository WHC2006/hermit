#include "cst_toml.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int cst_text_looks_json(const char *text) {
  if (!text)
    return 0;
  while (*text && isspace((unsigned char)*text))
    text++;
  /* Provider docs are always a top-level object. A leading '[' is a TOML
   * table header ([providers.x] / [[models]]), not a JSON array. */
  return *text == '{';
}

typedef struct {
  const char *p;
  const char *start;
  char *err;
  size_t err_sz;
} scan_t;

static void fail(scan_t *s, const char *msg) {
  if (!s->err || !s->err_sz)
    return;
  long line = 1, col = 1;
  for (const char *q = s->start; q < s->p; q++) {
    if (*q == '\n') {
      line++;
      col = 1;
    } else
      col++;
  }
  snprintf(s->err, s->err_sz, "toml:%ld:%ld: %s", line, col, msg);
}

static void skip_ws_comments(scan_t *s) {
  for (;;) {
    while (*s->p == ' ' || *s->p == '\t' || *s->p == '\r' || *s->p == '\n')
      s->p++;
    if (*s->p != '#')
      return;
    while (*s->p && *s->p != '\n')
      s->p++;
  }
}

static void skip_inline_ws(scan_t *s) {
  while (*s->p == ' ' || *s->p == '\t')
    s->p++;
  if (*s->p == '#')
    while (*s->p && *s->p != '\n')
      s->p++;
}

static int is_bare(char c) {
  return isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.';
}

static int read_key(scan_t *s, char *out, size_t n) {
  skip_inline_ws(s);
  if (*s->p == '"') {
    s->p++;
    size_t i = 0;
    while (*s->p && *s->p != '"' && i + 1 < n) {
      if (*s->p == '\\' && s->p[1])
        s->p++;
      out[i++] = *s->p++;
    }
    if (*s->p != '"') {
      fail(s, "unclosed key string");
      return -1;
    }
    s->p++;
    out[i] = 0;
    return 0;
  }
  if (!is_bare(*s->p) || *s->p == '.') {
    fail(s, "expected key");
    return -1;
  }
  size_t i = 0;
  while (is_bare(*s->p) && i + 1 < n)
    out[i++] = *s->p++;
  out[i] = 0;
  return 0;
}

static cJSON *parse_value(scan_t *s);

static cJSON *parse_string(scan_t *s) {
  if (*s->p != '"') {
    fail(s, "expected string");
    return NULL;
  }
  s->p++;
  char buf[4096];
  size_t i = 0;
  while (*s->p && *s->p != '"') {
    char c = *s->p++;
    if (c == '\\') {
      if (!*s->p) {
        fail(s, "trailing escape");
        return NULL;
      }
      c = *s->p++;
      switch (c) {
      case 'n':
        c = '\n';
        break;
      case 't':
        c = '\t';
        break;
      case 'r':
        c = '\r';
        break;
      case '"':
      case '\\':
        break;
      default:
        fail(s, "unknown escape");
        return NULL;
      }
    } else if (c == '\n') {
      fail(s, "newline in string");
      return NULL;
    }
    if (i + 1 >= sizeof(buf)) {
      fail(s, "string too long");
      return NULL;
    }
    buf[i++] = c;
  }
  if (*s->p != '"') {
    fail(s, "unclosed string");
    return NULL;
  }
  s->p++;
  buf[i] = 0;
  return cJSON_CreateString(buf);
}

static cJSON *parse_array(scan_t *s) {
  if (*s->p != '[') {
    fail(s, "expected '['");
    return NULL;
  }
  s->p++;
  cJSON *arr = cJSON_CreateArray();
  skip_ws_comments(s);
  if (*s->p == ']') {
    s->p++;
    return arr;
  }
  for (;;) {
    cJSON *v = parse_value(s);
    if (!v) {
      cJSON_Delete(arr);
      return NULL;
    }
    cJSON_AddItemToArray(arr, v);
    skip_ws_comments(s);
    if (*s->p == ',') {
      s->p++;
      skip_ws_comments(s);
      if (*s->p == ']') {
        s->p++;
        return arr;
      }
      continue;
    }
    if (*s->p == ']') {
      s->p++;
      return arr;
    }
    fail(s, "expected ',' or ']'");
    cJSON_Delete(arr);
    return NULL;
  }
}

static cJSON *parse_inline_table(scan_t *s) {
  if (*s->p != '{') {
    fail(s, "expected '{'");
    return NULL;
  }
  s->p++;
  cJSON *obj = cJSON_CreateObject();
  skip_ws_comments(s);
  if (*s->p == '}') {
    s->p++;
    return obj;
  }
  for (;;) {
    char key[128];
    if (read_key(s, key, sizeof(key)) != 0) {
      cJSON_Delete(obj);
      return NULL;
    }
    skip_inline_ws(s);
    if (*s->p != '=') {
      fail(s, "expected '='");
      cJSON_Delete(obj);
      return NULL;
    }
    s->p++;
    skip_ws_comments(s);
    cJSON *v = parse_value(s);
    if (!v) {
      cJSON_Delete(obj);
      return NULL;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(obj, key);
    cJSON_AddItemToObject(obj, key, v);
    skip_ws_comments(s);
    if (*s->p == ',') {
      s->p++;
      skip_ws_comments(s);
      if (*s->p == '}') {
        s->p++;
        return obj;
      }
      continue;
    }
    if (*s->p == '}') {
      s->p++;
      return obj;
    }
    fail(s, "expected ',' or '}'");
    cJSON_Delete(obj);
    return NULL;
  }
}

static cJSON *parse_number_or_bool(scan_t *s) {
  if (strncmp(s->p, "true", 4) == 0 && !is_bare(s->p[4])) {
    s->p += 4;
    return cJSON_CreateBool(1);
  }
  if (strncmp(s->p, "false", 5) == 0 && !is_bare(s->p[5])) {
    s->p += 5;
    return cJSON_CreateBool(0);
  }
  const char *start = s->p;
  if (*s->p == '+' || *s->p == '-')
    s->p++;
  if (!isdigit((unsigned char)*s->p)) {
    fail(s, "expected value");
    return NULL;
  }
  while (isdigit((unsigned char)*s->p))
    s->p++;
  int is_float = 0;
  if (*s->p == '.') {
    is_float = 1;
    s->p++;
    if (!isdigit((unsigned char)*s->p)) {
      fail(s, "bad float");
      return NULL;
    }
    while (isdigit((unsigned char)*s->p))
      s->p++;
  }
  if (*s->p == 'e' || *s->p == 'E') {
    is_float = 1;
    s->p++;
    if (*s->p == '+' || *s->p == '-')
      s->p++;
    if (!isdigit((unsigned char)*s->p)) {
      fail(s, "bad exponent");
      return NULL;
    }
    while (isdigit((unsigned char)*s->p))
      s->p++;
  }
  char tmp[64];
  size_t n = (size_t)(s->p - start);
  if (n >= sizeof(tmp)) {
    fail(s, "number too long");
    return NULL;
  }
  memcpy(tmp, start, n);
  tmp[n] = 0;
  if (is_float)
    return cJSON_CreateNumber(strtod(tmp, NULL));
  return cJSON_CreateNumber((double)strtoll(tmp, NULL, 10));
}

static cJSON *parse_value(scan_t *s) {
  skip_ws_comments(s);
  if (*s->p == '"')
    return parse_string(s);
  if (*s->p == '[')
    return parse_array(s);
  if (*s->p == '{')
    return parse_inline_table(s);
  return parse_number_or_bool(s);
}

/* Ensure path a.b.c exists as objects; return the leaf object (or a new
 * array element when as_array_item). */
static cJSON *ensure_path(cJSON *root, const char *path, int as_array_item) {
  char buf[256];
  snprintf(buf, sizeof(buf), "%s", path);
  char *parts[16];
  int n = 0;
  for (char *tok = strtok(buf, "."); tok && n < 16; tok = strtok(NULL, "."))
    parts[n++] = tok;
  if (n == 0)
    return root;
  cJSON *cur = root;
  for (int i = 0; i < n; i++) {
    int last = i == n - 1;
    cJSON *next = cJSON_GetObjectItemCaseSensitive(cur, parts[i]);
    if (last && as_array_item) {
      if (!cJSON_IsArray(next)) {
        cJSON_DeleteItemFromObjectCaseSensitive(cur, parts[i]);
        next = cJSON_CreateArray();
        cJSON_AddItemToObject(cur, parts[i], next);
      }
      cJSON *item = cJSON_CreateObject();
      cJSON_AddItemToArray(next, item);
      return item;
    }
    if (!cJSON_IsObject(next)) {
      cJSON_DeleteItemFromObjectCaseSensitive(cur, parts[i]);
      next = cJSON_CreateObject();
      cJSON_AddItemToObject(cur, parts[i], next);
    }
    cur = next;
  }
  return cur;
}

static int parse_header(scan_t *s, char *out, size_t n, int *array) {
  *array = 0;
  if (*s->p != '[') {
    fail(s, "expected '['");
    return -1;
  }
  s->p++;
  if (*s->p == '[') {
    *array = 1;
    s->p++;
  }
  skip_inline_ws(s);
  size_t i = 0;
  while (*s->p && *s->p != ']' && i + 1 < n) {
    if (*s->p == ' ' || *s->p == '\t')
      break;
    out[i++] = *s->p++;
  }
  out[i] = 0;
  skip_inline_ws(s);
  if (*array) {
    if (s->p[0] != ']' || s->p[1] != ']') {
      fail(s, "expected ']]'");
      return -1;
    }
    s->p += 2;
  } else {
    if (*s->p != ']') {
      fail(s, "expected ']'");
      return -1;
    }
    s->p++;
  }
  return out[0] ? 0 : -1;
}

cJSON *cst_toml_parse(const char *text, char *err, size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!text) {
    snprintf(err, err_sz, "empty toml");
    return NULL;
  }
  scan_t s = {.p = text, .start = text, .err = err, .err_sz = err_sz};
  cJSON *root = cJSON_CreateObject();
  cJSON *cur = root;
  skip_ws_comments(&s);
  while (*s.p) {
    skip_ws_comments(&s);
    if (!*s.p)
      break;
    if (*s.p == '[') {
      char header[256];
      int is_arr = 0;
      if (parse_header(&s, header, sizeof(header), &is_arr) != 0) {
        cJSON_Delete(root);
        return NULL;
      }
      cur = ensure_path(root, header, is_arr);
      skip_inline_ws(&s);
      if (*s.p == '\r')
        s.p++;
      if (*s.p == '\n')
        s.p++;
      else if (*s.p && *s.p != '#') {
        fail(&s, "junk after header");
        cJSON_Delete(root);
        return NULL;
      }
      continue;
    }
    char key[128];
    if (read_key(&s, key, sizeof(key)) != 0) {
      cJSON_Delete(root);
      return NULL;
    }
    skip_inline_ws(&s);
    if (*s.p != '=') {
      fail(&s, "expected '='");
      cJSON_Delete(root);
      return NULL;
    }
    s.p++;
    skip_ws_comments(&s);
    cJSON *v = parse_value(&s);
    if (!v) {
      cJSON_Delete(root);
      return NULL;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(cur, key);
    cJSON_AddItemToObject(cur, key, v);
    skip_inline_ws(&s);
    if (*s.p == '\r')
      s.p++;
    if (*s.p == '\n')
      s.p++;
    else if (*s.p && *s.p != '#') {
      fail(&s, "junk after value");
      cJSON_Delete(root);
      return NULL;
    }
  }
  return root;
}
