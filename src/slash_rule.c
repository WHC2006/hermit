#include "cst_slash_rule.h"
#include "os_compat.h"

#include <ctype.h>
#include <stdio.h>

static int slash_name_char(unsigned char c) {
  return isalnum(c) || c == '-' || c == '_' || c >= 0x80;
}

int cst_line_is_slash_command(const char *line) {
  if (!line || line[0] != '/')
    return 0;
  const char *p = line + 1;
  while (*p == ' ')
    p++;
  if (!*p || *p == '/' || *p == '\n' || *p == '\r')
    return 0;
  const char *start = p;
  while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
    if (!slash_name_char((unsigned char)*p))
      return 0;
    p++;
  }
  size_t len = (size_t)(p - start);
  if (!len || len > 63)
    return 0;
  char path[80];
  snprintf(path, sizeof(path), "/%.*s", (int)len, start);
  os_stat_t st;
  if (os_stat(path, &st) == 0)
    return 0;
  return 1;
}

int cst_slash_prefix_ok(const char *line, size_t cur) {
  if (!line || !cur || line[0] != '/')
    return 0;
  if (cur > 64)
    return 0;
  for (size_t i = 1; i < cur; i++)
    if (!slash_name_char((unsigned char)line[i]))
      return 0;
  if (cur == 1)
    return 1;
  char path[80];
  snprintf(path, sizeof(path), "/%.*s", (int)(cur - 1), line + 1);
  os_stat_t st;
  if (os_stat(path, &st) == 0)
    return 0;
  return 1;
}
