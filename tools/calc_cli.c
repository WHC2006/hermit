/* calc_cli: the math kernel on the command line, for tests/math_eval and for
 * poking at the kernel by hand.
 *
 * It deliberately mirrors the `calc` tool's argument handling instead of
 * re-deciding anything, so a pass rate measured through this binary is a
 * property of what the agent actually gets.
 *
 *   calc_cli simplify "<expr>"
 *   calc_cli diff    "<expr>" [var]
 *   calc_cli eval    "<expr>" [subs]
 *   calc_cli equiv   "<a>" "<b>"
 *   calc_cli check   "<f>" "<F>" [var]
 *   calc_cli solve   "<eq>" [var]
 *
 * Exit code 0 on a verdict, 2 on a refusal (the reason goes to stderr).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cst_math.h"

/* The kernel records the domain restriction a cancellation used up. Printing
 * it on its own line keeps the answer parseable by tests/math_eval (which
 * compares the value exactly) while keeping the restriction impossible to
 * miss — the whole point of not lying about a hole. */
static void print_conditions(cst_math_t *k) {
  const char *c = cst_math_conditions(k);
  if (c && *c)
    printf("  domain: %s\n", c);
}

static int usage(void) {
  fprintf(stderr,
          "usage: calc_cli <op> <expr> [b|var|subs]\n"
          "  op: simplify | latex | mathml | diff | integrate | eval | equiv |"
          " check | solve | cancel\n");
  return 2;
}

int main(int argc, char **argv) {
  if (argc < 3)
    return usage();
  const char *op = argv[1];
  const char *a = argv[2];
  const char *b = argc > 3 ? argv[3] : NULL;
  const char *c = argc > 4 ? argv[4] : NULL;

  cst_math_t *k = cst_math_new();
  if (!k) {
    fprintf(stderr, "calc_cli: out of memory\n");
    return 2;
  }
  char *res = NULL;
  if (strcmp(op, "simplify") == 0) {
    res = cst_math_simplify(k, a);
    if (res) {
      printf("canonical form: %s\n", res);
      print_conditions(k);
    }
  } else if (strcmp(op, "latex") == 0) {
    res = cst_math_to_latex(k, a);
    if (res) {
      printf("%s\n", res);
      print_conditions(k);
    }
  } else if (strcmp(op, "mathml") == 0) {
    res = cst_math_to_mathml(k, a, 0);
    if (res)
      printf("%s\n", res);
  } else if (strcmp(op, "diff") == 0) {
    res = cst_math_diff(k, a, b ? b : "x");
    if (res) {
      printf("d/d%s = %s\n", b ? b : "x", res);
      print_conditions(k);
    }
  } else if (strcmp(op, "eval") == 0) {
    res = cst_math_eval_text(k, a, b ? b : "");
    if (res)
      printf("%s\n", res);
  } else if (strcmp(op, "equiv") == 0) {
    if (!b) {
      fprintf(stderr, "calc_cli: equiv needs two expressions\n");
      cst_math_free(k);
      return 2;
    }
    res = cst_math_equiv_text(k, a, b);
    if (res)
      printf("%s\n", res);
  } else if (strcmp(op, "check") == 0) {
    if (!b) {
      fprintf(stderr, "calc_cli: check needs f and F\n");
      cst_math_free(k);
      return 2;
    }
    res = cst_math_check_text(k, a, b, c ? c : "x");
    if (res)
      printf("%s\n", res);
  } else if (strcmp(op, "integrate") == 0) {
    res = cst_math_integrate_text(k, a, b ? b : "x");
    if (res) {
      printf("integral: %s\n", res);
      print_conditions(k);
    }
  } else if (strcmp(op, "cancel") == 0) {
    res = cst_math_cancel_text(k, a, b ? b : "x");
    if (res) {
      printf("lowest terms: %s\n", res);
      print_conditions(k);
    }
  } else if (strcmp(op, "solve") == 0) {
    res = cst_math_solve_text(k, a, b ? b : "x");
    if (res)
      printf("%s\n", res);
  } else {
    cst_math_free(k);
    return usage();
  }
  if (!res) {
    const char *e = cst_math_error(k);
    fprintf(stderr, "refused: %s\n", e && *e ? e : "the kernel cannot decide this");
    cst_math_free(k);
    return 2;
  }
  free(res);
  cst_math_free(k);
  return 0;
}
