/* The math kernel must be exact where it claims exactness and must refuse
 * where it cannot decide. Both halves are tested: a "correct" refusal is a
 * pass, and a silently wrong answer is the failure mode worth catching. */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cst_math.h"

static int failures;
static int checks;

static void ok(int cond, const char *what, const char *got) {
  checks++;
  if (!cond) {
    failures++;
    fprintf(stderr, "FAIL %s\n     got: %s\n", what, got ? got : "(null)");
  }
}

#define CHECK_TEXT(expr, want)                                                 \
  do {                                                                         \
    char *t_ = (expr);                                                         \
    ok(t_ && strcmp(t_, (want)) == 0, (want), t_);                             \
    free(t_);                                                                  \
  } while (0)

#define CHECK_HAS(expr, needle)                                                \
  do {                                                                         \
    char *t_ = (expr);                                                         \
    ok(t_ && strstr(t_, (needle)) != NULL, ("contains " needle), t_);          \
    free(t_);                                                                  \
  } while (0)

#define CHECK_REFUSED(expr, needle)                                            \
  do {                                                                         \
    char *t_ = (expr);                                                         \
    ok(t_ == NULL && strstr(cst_math_error(k), (needle)) != NULL,              \
       ("refused: " needle), t_ ? t_ : cst_math_error(k));                     \
    free(t_);                                                                  \
  } while (0)

int main(void) {
  cst_math_t *k = cst_math_new();
  if (!k) {
    fprintf(stderr, "cst_math_new failed\n");
    return 1;
  }

  /* ---- exact arithmetic: 0.1 + 0.2 is 3/10, not 0.30000000000000004 ---- */
  CHECK_TEXT(cst_math_simplify(k, "0.1 + 0.2"), "3/10");
  CHECK_TEXT(cst_math_simplify(k, "1/3 + 1/6"), "1/2");
  CHECK_TEXT(cst_math_simplify(k, "2^70"), "1180591620717411303424");
  CHECK_TEXT(cst_math_simplify(k, "(1/3)*3"), "1");

  /* ---- canonical form: expansion, like terms, ordering ---- */
  CHECK_TEXT(cst_math_simplify(k, "(x+1)^2"), "x^2 + 2*x + 1");
  CHECK_TEXT(cst_math_simplify(k, "(x+1)*(x-1)"), "x^2 - 1");
  CHECK_TEXT(cst_math_simplify(k, "x + x + x"), "3*x");
  CHECK_TEXT(cst_math_simplify(k, "x - x"), "0");
  CHECK_TEXT(cst_math_simplify(k, "(x+y)^2"),
             "x^2 + 2*x*y + y^2");
  CHECK_TEXT(cst_math_simplify(k, "x*x^2"), "x^3");
  CHECK_TEXT(cst_math_simplify(k, "-(2*x)"), "-2*x");

  /* ---- constant folding must not conflate "not a number" with "zero" ----
   * A compound argument that expands to a single constant is exact; an
   * argument that is not constant must stay symbolic. Getting this backwards
   * made sqrt(2) print as 0. */
  CHECK_TEXT(cst_math_simplify(k, "sqrt(2)"), "sqrt(2)");
  CHECK_TEXT(cst_math_simplify(k, "sqrt(4)"), "2");
  CHECK_TEXT(cst_math_simplify(k, "sqrt(9/4)"), "3/2");
  CHECK_TEXT(cst_math_simplify(k, "sin(0)"), "0");
  CHECK_TEXT(cst_math_simplify(k, "cos(0)"), "1");
  CHECK_TEXT(cst_math_simplify(k, "ln(1)"), "0");
  CHECK_TEXT(cst_math_simplify(k, "exp(0)"), "1");
  CHECK_TEXT(cst_math_simplify(k, "abs(-3)"), "3");
  CHECK_TEXT(cst_math_simplify(k, "ln(2)"), "ln(2)");
  CHECK_TEXT(cst_math_simplify(k, "exp(1)"), "exp(1)");
  /* a power too large for exact arithmetic stays a power, unrounded */
  CHECK_TEXT(cst_math_simplify(k, "2^2^2^2^2"), "2^(2^(2^4))");

  /* implicit multiplication and function syntax */
  CHECK_TEXT(cst_math_simplify(k, "3x + 2x"), "5*x");
  CHECK_TEXT(cst_math_simplify(k, "2(x+1)"), "2*x + 2");
  CHECK_TEXT(cst_math_simplify(k, "sin(x)*sin(x)"), "sin(x)^2");
  /* an unknown name is a variable product, never an invented function */
  CHECK_TEXT(cst_math_simplify(k, "foo(x)"), "x*foo");

  /* ---- differentiation ---- */
  CHECK_TEXT(cst_math_diff(k, "x^3", "x"), "3*x^2");
  CHECK_TEXT(cst_math_diff(k, "x^2 sin(x)", "x"),
             "x^2*cos(x) + 2*x*sin(x)");
  CHECK_TEXT(cst_math_diff(k, "sin(x)^2 + cos(x)^2", "x"), "0");
  CHECK_TEXT(cst_math_diff(k, "exp(x)", "x"), "exp(x)");
  CHECK_TEXT(cst_math_diff(k, "ln(x)", "x"), "1/x");
  CHECK_TEXT(cst_math_diff(k, "x*exp(x)", "x"), "x*exp(x) + exp(x)");
  /* a derivative with respect to a variable that does not appear is 0 */
  CHECK_TEXT(cst_math_diff(k, "y^2", "x"), "0");
  /* diff of an unimplemented function refuses instead of guessing */
  CHECK_REFUSED(cst_math_diff(k, "abs(x)", "x"), "not implemented");

  /* ---- numeric evaluation: exact when rational, else a decimal ---- */
  CHECK_HAS(cst_math_eval_text(k, "x^2 + 2*x + 1", "x=3"), "exact: 16");
  CHECK_HAS(cst_math_eval_text(k, "1/3 + 1/6", NULL), "exact: 1/2");
  CHECK_HAS(cst_math_eval_text(k, "sqrt(2)", NULL), "decimal: 1.41421");
  CHECK_HAS(cst_math_eval_text(k, "pi", NULL), "3.14159");
  /* a free variable is an error, not a silent 0 */
  CHECK_REFUSED(cst_math_eval_text(k, "x + 1", NULL), "free variable");
  CHECK_REFUSED(cst_math_eval_text(k, "x + 1", "y=2"), "free variable");
  CHECK_REFUSED(cst_math_eval_text(k, "1/0", NULL), "division by zero");
  CHECK_REFUSED(cst_math_eval_text(k, "sqrt(-1)", NULL), "sqrt of a negative");

  /* ---- equivalence: identical, undecided, disagreeing ----
   *
   * Three verdicts, not two. Agreeing samples prove nothing, so the answer is
   * UNDECIDED; a sampled counterexample IS a proof, so the answer is DISAGREE.
   * Calling both "NOT IDENTICAL" made the kernel claim a verdict it had not
   * reached, and a model that quotes that line believes a correct step is
   * wrong. */
  CHECK_HAS(cst_math_equiv_text(k, "(x+1)^2", "x^2 + 2*x + 1"), "IDENTICAL");
  CHECK_HAS(cst_math_equiv_text(k, "(x+1)^2", "x^2 + 2*x + 2"), "DISAGREE");
  CHECK_HAS(cst_math_equiv_text(k, "(x+1)^2", "x^2 + 2*x + 2"), "DISAGREE");
  /* transcendental identities cannot be proven here: the verdict must say
   * UNDECIDED and that sampling is necessary-but-not-proof */
  CHECK_HAS(cst_math_equiv_text(k, "sin(x)^2 + cos(x)^2", "1"), "UNDECIDED");
  CHECK_HAS(cst_math_equiv_text(k, "sin(x)^2 + cos(x)^2", "1"),
            "necessary, not proof");
  /* one function, two spellings: must be IDENTICAL, not UNDECIDED */
  CHECK_HAS(cst_math_equiv_text(k, "1/x", "x^(-1)"), "IDENTICAL");
  CHECK_HAS(cst_math_equiv_text(k, "sqrt(2)", "2^(1/2)"), "IDENTICAL");
  /* the identical-verdict path must be the exact one, not the sampler */
  CHECK_HAS(cst_math_equiv_text(k, "x+x", "2*x"), "IDENTICAL");

  /* ---- exact constants: sin(pi) is 0, not 1.2e-16 ----
   *
   * A float answer here is worse than a refusal: a derivation writes it down
   * as "approximately zero" and then treats it as if zero had been proven. */
  CHECK_HAS(cst_math_simplify(k, "sin(pi)"), "0");
  CHECK_HAS(cst_math_simplify(k, "cos(pi)"), "-1");
  CHECK_HAS(cst_math_simplify(k, "sin(pi/6)"), "1/2");
  /* irrational-valued angles must stay put rather than be rounded */
  CHECK_HAS(cst_math_simplify(k, "sin(pi/3)"), "sin");

  /* ---- exact roots: both spellings fold the same way ---- */
  CHECK_HAS(cst_math_simplify(k, "8^(1/3)"), "2");
  CHECK_HAS(cst_math_simplify(k, "2^(1/3)"), "2^(1/3)");

  /* ---- substitution check: is f the derivative of F? ---- */
  CHECK_HAS(cst_math_check_text(k, "2*x", "x^2", "x"), "IDENTICAL");
  CHECK_HAS(cst_math_check_text(k, "2*x + 1", "x^2", "x"), "DISAGREE");

  /* ---- solving ---- */
  CHECK_HAS(cst_math_solve_text(k, "2*x + 6 = 0", "x"), "x = -3");
  CHECK_HAS(cst_math_solve_text(k, "x^2 - 5*x + 6 = 0", "x"), "x = 3");
  CHECK_HAS(cst_math_solve_text(k, "x^2 - 5*x + 6 = 0", "x"), "x = 2");
  /* the check line must fire: both roots substitute back to exactly 0 */
  CHECK_HAS(cst_math_solve_text(k, "x^2 - 5*x + 6 = 0", "x"), "both roots");
  CHECK_HAS(cst_math_solve_text(k, "x^2 + 1 = 0", "x"), "no real solution");
  /* cubic is now solved exactly when it factors; see the cubic group below */
  CHECK_HAS(cst_math_solve_text(k, "sin(x) = 0", "x"), "non-polynomial");
  CHECK_HAS(cst_math_solve_text(k, "x = x", "x"), "IDENTITY");

  /* ---- rational cancellation: the quotient in lowest terms ---- */
  CHECK_TEXT(cst_math_cancel_text(k, "(x^2-1)/(x-1)", "x"), "x + 1");
  CHECK_TEXT(cst_math_cancel_text(k, "(x^3-1)/(x-1)", "x"), "x^2 + x + 1");
  CHECK_TEXT(cst_math_cancel_text(k, "(x^2-1)/(x^2+2*x+1)", "x"),
             "(x - 1)/(x + 1)");
  CHECK_TEXT(cst_math_cancel_text(k, "(x-1)/(-x+1)", "x"), "-1");
  CHECK_TEXT(cst_math_cancel_text(k, "(2*x^2-2)/(2*x-2)", "x"), "x + 1");
  /* simplify rides the same path, so a division stops being opaque */
  CHECK_TEXT(cst_math_simplify(k, "(x^2-1)/(x-1)"), "x + 1");
  /* already lowest terms: refused, not silently "simplified" to itself */
  CHECK_REFUSED(cst_math_cancel_text(k, "x/(x+1)", "x"), "lowest terms");

  /* ---- integration: every answer is differentiated back ---- */
  CHECK_HAS(cst_math_integrate_text(k, "x^2", "x"), "1/3*x^3");
  CHECK_HAS(cst_math_integrate_text(k, "3*x^2 + 2*x + 1", "x"),
            "x^3 + x^2 + x");
  CHECK_HAS(cst_math_integrate_text(k, "cos(x)", "x"), "sin(x)");
  CHECK_HAS(cst_math_integrate_text(k, "sin(x)", "x"), "-cos(x)");
  CHECK_HAS(cst_math_integrate_text(k, "exp(x)", "x"), "exp(x)");
  CHECK_HAS(cst_math_integrate_text(k, "1/x", "x"), "ln(x)");
  CHECK_HAS(cst_math_integrate_text(k, "1/(x+1)", "x"), "ln(x + 1)");
  CHECK_HAS(cst_math_integrate_text(k, "ln(x)", "x"), "x*ln(x) - x");
  /* the constant is always named, never silently dropped */
  CHECK_HAS(cst_math_integrate_text(k, "x", "x"), "+ C");
  /* needs parts or substitution: refused by name, not guessed */
  CHECK_REFUSED(cst_math_integrate_text(k, "x*exp(x)", "x"),
                "integration by parts");
  CHECK_REFUSED(cst_math_integrate_text(k, "sin(2*x)", "x"), "substitution");

  /* ---- cubic: exact only when it factors completely ---- */
  CHECK_HAS(cst_math_solve_text(k, "x^3 - 6*x^2 + 11*x - 6 = 0", "x"),
            "x = 1 or 2 or 3");
  CHECK_HAS(cst_math_solve_text(k, "x^3 - 6*x^2 + 11*x - 6 = 0", "x"),
            "exactly 0");
  /* a negative discriminant leaves only the real roots: a real answer */
  CHECK_HAS(cst_math_solve_text(k, "x^3 - 1 = 0", "x"), "x = 1");
  /* one rational root, irrational pair: partial result is refused */
  CHECK_HAS(cst_math_solve_text(k, "x^3 - 2*x + 1 = 0", "x"),
            "not a perfect square");
  /* nothing rational: Cardano is not implemented, and it says so */
  CHECK_HAS(cst_math_solve_text(k, "x^3 + x + 1 = 0", "x"), "Cardano");
  CHECK_HAS(cst_math_solve_text(k, "x^4 - 5*x^2 + 4 = 0", "x"), "degree 4");

  /* ---- LaTeX: the display copy of the same tree ----
   * Exact text, because KaTeX either gets a well-formed string or shows a red
   * error: there is no "close enough" here. */
  CHECK_TEXT(cst_math_to_latex(k, "(x+1)^2"), "x^{2} + 2x + 1");
  CHECK_TEXT(cst_math_to_latex(k, "1/3*x^2"), "\\frac{1}{3}x^{2}");
  CHECK_TEXT(cst_math_to_latex(k, "1/(x+1)"), "\\frac{1}{x + 1}");
  CHECK_TEXT(cst_math_to_latex(k, "sqrt(x)"), "\\sqrt{x}");
  CHECK_TEXT(cst_math_to_latex(k, "abs(x)"), "\\left|x\\right|");
  CHECK_TEXT(cst_math_to_latex(k, "exp(x)"), "e^{x}");
  CHECK_TEXT(cst_math_to_latex(k, "sin(x)"), "\\sin\\left(x\\right)");
  CHECK_TEXT(cst_math_to_latex(k, "asin(x)"), "\\arcsin\\left(x\\right)");
  CHECK_TEXT(cst_math_to_latex(k, "pi"), "\\pi");
  CHECK_TEXT(cst_math_to_latex(k, "-1/2"), "-\\frac{1}{2}");
  CHECK_TEXT(cst_math_to_latex(k, "e^x*ln(x)"),
             "e^{x} \\cdot \\ln\\left(x\\right)");
  CHECK_TEXT(cst_math_to_latex(k, "abc"), "\\mathrm{abc}");
  /* the canonical form is what gets typeset when there is one */
  CHECK_TEXT(cst_math_to_latex(k, "(x^2-1)/(x-1)"), "x + 1");
  /* a parse error is still a refusal: there is nothing to typeset */
  CHECK_REFUSED(cst_math_to_latex(k, "x +"), "end of the expression");

  /* ---- unary minus binds looser than '^' ---- */
  CHECK_TEXT(cst_math_simplify(k, "-x^2"), "-x^2");
  CHECK_TEXT(cst_math_simplify(k, "-2^2"), "-4");
  CHECK_TEXT(cst_math_simplify(k, "-x^2+1"), "-x^2 + 1");
  CHECK_TEXT(cst_math_simplify(k, "x*-y"), "-x*y");

  /* ---- regression: a zeroed upoly_t is not a rational polynomial ----
   * memset left d == 0, which rat_add treated as a zero denominator and
   * collapsed to 0, so every cancellation silently failed. */
  CHECK_TEXT(cst_math_cancel_text(k, "(x^2-4)/(x-2)", "x"), "x + 2");

  /* ---- refusals must be explained, never silent ---- */
  CHECK_REFUSED(cst_math_simplify(k, "x +"), "end of the expression");
  CHECK_REFUSED(cst_math_simplify(k, "(x+1"), "expected ')'");
  /* an unknown function name is an implicit product of variables: refused
   * only when the leftover does not parse, so check both shapes */
  CHECK_REFUSED(cst_math_simplify(k, "2 @ 3"), "trailing input");

  /* deep nesting must not blow the stack */
  {
    char deep[512];
    size_t i = 0;
    for (int q = 0; q < 100; q++)
      deep[i++] = '(';
    deep[i++] = 'x';
    for (int q = 0; q < 100; q++)
      deep[i++] = ')';
    deep[i] = 0;
    char *t = cst_math_simplify(k, deep);
    ok(t == NULL || strcmp(t, "x") == 0, "deep nesting handled", t);
    free(t);
  }

  /* determinism: the same expression prints the same bytes every time */
  {
    char *a = cst_math_simplify(k, "(y+x)*(x+y)");
    char *b = cst_math_simplify(k, "(x+y)*(y+x)");
    ok(a && b && strcmp(a, b) == 0, "canonical form is order-independent", a);
    free(a);
    free(b);
  }

  cst_math_free(k);
  printf("test_math_kernel: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
