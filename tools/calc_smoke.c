/* End-to-end through the real tool entry point: build a calc call the way the
 * runtime does, run it, print the result the model would see. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cst_tools.h"

static void set(ctl_tool_call_t *c, const char *k, const char *v) {
  ctl_arg_t *a = &c->args[c->nargs++];
  snprintf(a->key, sizeof a->key, "%s", k);
  a->value = strdup(v);
  a->value_len = strlen(v);
}

static void run(const char *op, const char *expr, const char *b,
                const char *var, const char *subs) {
  ctl_tool_call_t c;
  memset(&c, 0, sizeof c);
  snprintf(c.name, sizeof c.name, "calc");
  set(&c, "op", op);
  set(&c, "expr", expr);
  if (b)
    set(&c, "b", b);
  if (var)
    set(&c, "var", var);
  if (subs)
    set(&c, "subs", subs);
  cst_tool_result_t r;
  cst_tool_ctx_t ctx;
  memset(&ctx, 0, sizeof ctx);
  cst_tool_run(&ctx, &c, &r);
  printf("calc op=%-8s expr=%-22s -> %s (exit %d)\n", op, expr,
         r.out ? r.out : "(none)", r.exit_code);
  cst_tool_result_free(&r);
  /* the call owns its argument values (ctl_tool_call_t.c) */
  cst_tool_call_clear(&c);
}

int main(void) {
  run("equiv", "(x+1)^2", "x^2 + 2*x + 1", NULL, NULL);
  run("check", "2*x", "x^2", "x", NULL);
  run("eval", "x^2 - 5*x + 6", NULL, "x", "x=3");
  run("diff", "x^2 sin(x)", NULL, "x", NULL);
  run("solve", "x^2 - 5*x + 6 = 0", NULL, "x", NULL);
  run("simplify", "0.1 + 0.2", NULL, NULL, NULL);
  run("diff", "abs(x)", NULL, "x", NULL);
  return 0;
}
