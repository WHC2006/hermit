#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cst_tools.h"
#include "cst_util.h"
#include "tools_internal.h"

/* Accepts `[ ] x`, `- [x] x`, `[~] x`, `* [-] x`; bare lines count as todo. */
static int todo_line(const char *s, size_t n, char *mark, const char **text,
                     size_t *tn) {
  while (n && (*s == ' ' || *s == '\t')) {
    s++;
    n--;
  }
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\r' || s[n - 1] == '\t'))
    n--;
  if (n && (*s == '-' || *s == '*') && n > 1 && s[1] == ' ') {
    s += 2;
    n -= 2;
  }
  if (!n)
    return 0;
  *mark = ' ';
  if (n >= 3 && s[0] == '[' && s[2] == ']') {
    char m = s[1];
    if (m == 'x' || m == 'X')
      *mark = 'x';
    else if (m == '~' || m == '-' || m == '>' || m == '/')
      *mark = '~';
    s += 3;
    n -= 3;
    while (n && *s == ' ') {
      s++;
      n--;
    }
  }
  if (!n)
    return 0;
  *text = s;
  *tn = n;
  return 1;
}

int cst_tool_todo_write(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c,
                        cst_tool_result_t *r) {
  size_t len = 0;
  const char *todos = tool_arg_n(c, "todos", &len);
  if (!todos)
    return tool_set_result(r, "error: missing todos", 1);
  cst_buf_t list = {0};
  int total = 0, done = 0, doing = 0;
  for (size_t i = 0; i < len;) {
    const char *e = memchr(todos + i, '\n', len - i);
    size_t end = e ? (size_t)(e - todos) : len;
    char mark;
    const char *text;
    size_t tn;
    if (todo_line(todos + i, end - i, &mark, &text, &tn)) {
      cst_buf_printf(&list, "[%c] ", mark);
      cst_buf_append(&list, text, tn);
      cst_buf_puts(&list, "\n");
      total++;
      done += mark == 'x';
      doing += mark == '~';
    }
    i = end + 1;
  }
  if (!total) {
    cst_buf_free(&list);
    return tool_set_result(r, "error: no todo items (one per line: `[ ] task`)",
                           1);
  }
  if (ctx->set_todo)
    ctx->set_todo(list.buf, ctx->todo_ud);
  cst_buf_t b = {0};
  cst_buf_printf(&b, "todo list updated: %d/%d done, %d in progress\n", done,
                 total, doing);
  cst_buf_append(&b, list.buf, list.len);
  cst_buf_free(&list);
  return tool_take_buf(r, &b, 0);
}

int cst_tool_ask_user(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c,
                      cst_tool_result_t *r) {
  const char *q = tool_arg(c, "question");
  const char *opts = tool_arg(c, "options");
  if (!q || !q[0])
    return tool_set_result(r, "error: missing question", 1);
  if (!ctx->ask)
    return tool_set_result(r,
                           "error: no interactive user is available (headless "
                           "run). Decide yourself and state the assumption "
                           "in your answer.",
                           1);
  char ans[2048];
  ans[0] = 0;
  if (ctx->ask(q, opts, ans, sizeof(ans), ctx->ask_ud) != 0)
    return tool_set_result(r,
                           "the user dismissed the question without "
                           "answering; continue with your best judgement",
                           1);
  return tool_set_resultf(r, 0, "user answered: %s", ans);
}
