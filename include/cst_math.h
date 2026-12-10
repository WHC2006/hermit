#ifndef CST_MATH_H
#define CST_MATH_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * A small exact/numeric math kernel: expression parsing, canonical form
 * (expanded, like terms combined, exact rational coefficients), symbolic
 * differentiation, numeric evaluation, equivalence checking and solving
 * linear/quadratic equations.
 *
 * It is not a CAS: what it cannot do it says so, and it never invents a
 * "prettier" answer it cannot justify. Exact coefficients are 128-bit
 * rationals; when a coefficient outgrows that the canonical form is refused
 * rather than rounded, and the caller keeps the expression symbolic.
 *
 * Text conventions: `^` is power (right associative), `*` `/` `+` `-` as
 * usual, implicit multiplication (`2x`, `3(x+1)`, `2 sin(x)`), functions
 * sin cos tan asin acos atan sqrt exp ln log abs min max, constants pi and e.
 * log is the natural logarithm.
 *
 * min(a,b) and max(a,b) take exactly two arguments and are parsed into the
 * exact identities min(a,b) = (a+b-|a-b|)/2 and max(a,b) = (a+b+|a-b|)/2, so
 * their canonical form, derivative and value are the |.| ones rather than a
 * second implementation of the same function. One argument or three is
 * refused by name.
 */

typedef struct cst_math cst_math_t;

cst_math_t *cst_math_new(void);
void cst_math_free(cst_math_t *m);
/* Last error message ("" when none). Valid until the next call. */
const char *cst_math_error(const cst_math_t *m);
/* Significant decimal digits of the numeric evaluator (long double). */
int cst_math_digits(void);
/* Domain conditions the last simplification quietly used up, e.g.
 * "x = 1" for (x^2-1)/(x-1) -> x+1. "" when the answer holds everywhere.
 * Valid until the next call on the same kernel; never NULL. */
const char *cst_math_conditions(const cst_math_t *m);

/* Canonical form: expanded, like terms combined, exact rational
 * coefficients, terms ordered by descending degree. malloc'd or NULL. */
char *cst_math_simplify(cst_math_t *m, const char *expr);
/* d/d<var>, simplified. NULL when the expression is not differentiable
 * with the rules implemented here (the error says which node). */
char *cst_math_diff(cst_math_t *m, const char *expr, const char *var);
/* Exact value when the result is rational, plus a decimal approximation.
 * subs is "x=1.3,y=-2" (may be empty). */
char *cst_math_eval_text(cst_math_t *m, const char *expr, const char *subs);
/* 0 on success, *out set. */
int cst_math_eval_num(cst_math_t *m, const char *expr, const char *subs,
                      long double *out);

/* Verdict text: "identical" when the canonical forms match exactly,
 * otherwise the numeric deviation over sampled points. */
char *cst_math_equiv_text(cst_math_t *m, const char *a, const char *b);
/* Substitution check: is d/d<var>(F) equal to f? Verdict text. */
char *cst_math_check_text(cst_math_t *m, const char *f, const char *F,
                          const char *var);
/* Solve eq ("lhs = rhs"; a bare expression means "= 0") for var. Exact for
 * degree 1 and 2; degree 3 is attempted only when it factors over the
 * rationals, and anything else is refused by name. */
char *cst_math_solve_text(cst_math_t *m, const char *eq, const char *var);
/* Antiderivative of expr with respect to var (constant of integration
 * dropped, and said so). Covers polynomials, 1/x, and the standard table
 * entries; refuses everything else rather than guessing. */
char *cst_math_integrate_text(cst_math_t *m, const char *expr, const char *var);
/* Lowest-terms form of a rational function. NULL when expr is not one. */
char *cst_math_cancel_text(cst_math_t *m, const char *expr, const char *var);
/* The same expression as LaTeX, for typesetting. The canonical form is used
 * when one exists, otherwise the expression as it was parsed (a display copy
 * makes no claim about simplification). Only a parse error refuses. Output is
 * bare: no $ delimiters, and every construct is KaTeX-supported. */
char *cst_math_to_latex(cst_math_t *m, const char *expr);
/* The same expression as MathML, for a browser that typesets without script
 * or a font download (display=1 for a block formula). Same canonical form as
 * cst_math_to_latex; only a parse error refuses. */
char *cst_math_to_mathml(cst_math_t *m, const char *expr, int display);

#ifdef __cplusplus
}
#endif

#endif
