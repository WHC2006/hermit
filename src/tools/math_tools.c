/* calc: the numerical/symbolic re-check the math mode needs.
 *
 * A derivation is only as good as the step that can be re-tested from the
 * outside. This tool is that outside: it answers "does this actually equal
 * that", "is this really the derivative", "what does this evaluate to",
 * without asking the model to trust its own memory of an identity.
 *
 * Every answer states what it is: an exact rational, a decimal from long
 * double, or an outright refusal naming the reason. There is no third
 * category where the tool guesses.
 */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cst_math.h"
#include "cst_util.h"
#include "tools_internal.h"

/* Run one operation, appending a labelled verdict to b. Returns 0 on a
 * usable answer, -1 when the kernel refused (the reason is appended). */
static int run_op(cst_math_t *k, const char *op, const char *expr,
                  const char *expr2, const char *var, const char *subs,
                  cst_buf_t *b) {
  char *res = NULL;
  if (strcmp(op, "simplify") == 0 || strcmp(op, "exact") == 0) {
    res = cst_math_simplify(k, expr);
    if (res)
      cst_buf_printf(b, "canonical form: %s", res);
  } else if (strcmp(op, "latex") == 0 || strcmp(op, "typeset") == 0) {
    res = cst_math_to_latex(k, expr);
    if (res)
      cst_buf_printf(b, "%s", res);
  } else if (strcmp(op, "mathml") == 0) {
    res = cst_math_to_mathml(k, expr, 0);
    if (res)
      cst_buf_printf(b, "%s", res);
  } else if (strcmp(op, "diff") == 0) {
    res = cst_math_diff(k, expr, var);
    if (res)
      cst_buf_printf(b, "d/d%s = %s", var, res);
  } else if (strcmp(op, "eval") == 0 || strcmp(op, "value") == 0) {
    res = cst_math_eval_text(k, expr, subs);
    if (res)
      cst_buf_puts(b, res);
  } else if (strcmp(op, "equiv") == 0) {
    if (!expr2 || !*expr2) {
      cst_buf_puts(b, "error: equiv needs a second expression (b) to compare "
                      "with");
      return -1;
    }
    res = cst_math_equiv_text(k, expr, expr2);
    if (res)
      cst_buf_puts(b, res);
  } else if (strcmp(op, "check") == 0) {
    /* antisubstitution: is `expr` the derivative of `expr2`? */
    if (!expr2 || !*expr2) {
      cst_buf_puts(b, "error: check needs F in b: check(f, F) asks whether "
                      "d/d<var> F == f");
      return -1;
    }
    res = cst_math_check_text(k, expr, expr2, var);
    if (res)
      cst_buf_puts(b, res);
  } else if (strcmp(op, "integrate") == 0 || strcmp(op, "integral") == 0) {
    res = cst_math_integrate_text(k, expr, var);
    if (res)
      cst_buf_printf(b, "integral: %s", res);
  } else if (strcmp(op, "cancel") == 0) {
    res = cst_math_cancel_text(k, expr, var);
    if (res)
      cst_buf_printf(b, "lowest terms: %s", res);
  } else if (strcmp(op, "solve") == 0) {
    res = cst_math_solve_text(k, expr, var);
    if (res)
      cst_buf_puts(b, res);
  } else {
    cst_buf_printf(b, "error: unknown op '%s' (simplify | latex | mathml | "
                      "diff | integrate | eval | equiv | check | solve | "
                      "cancel)",
                   op);
    free(res);
    return -1;
  }
  if (!res) {
    const char *e = cst_math_error(k);
    cst_buf_printf(b, "refused: %s", e && *e ? e : "the kernel cannot decide "
                                                "this");
    return -1;
  }
  free(res);
  return 0;
}

int cst_tool_calc(const cst_tool_ctx_t *ctx, const ctl_tool_call_t *c,
                  cst_tool_result_t *r) {
  (void)ctx;
  const char *op = tool_arg(c, "op");
  const char *expr = tool_arg(c, "expr");
  const char *expr2 = tool_arg(c, "b");
  const char *var = tool_arg(c, "var");
  const char *subs = tool_arg(c, "subs");
  if (!op || !*op)
    op = "simplify";
  if (!expr || !*expr)
    return tool_set_result(r,
                           "error: calc needs an expression in \"expr\"", 1);
  if (!var || !*var)
    var = "x";

  cst_math_t *k = cst_math_new();
  if (!k)
    return tool_set_result(r, "error: out of memory", 1);
  cst_buf_t b = {0};
  int rc = run_op(k, op, expr, expr2, var, subs ? subs : "", &b);
  cst_math_free(k);
  if (!b.len) {
    cst_buf_free(&b);
    return tool_set_result(r, "error: the calculator produced no output", 1);
  }
  /* A refusal is still information the caller must see, so the text always
   * reaches the model; the exit code says whether it was a verdict. */
  tool_take_buf(r, &b, rc == 0 ? 0 : 2);
  return 0;
}
