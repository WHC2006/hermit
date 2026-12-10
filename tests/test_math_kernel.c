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
  /* a name followed by '(' is a call, and an unknown *compound* name is refused
   * rather than read as a product. The old rule — "any unknown name is a
   * variable product" — is what made log10(x) silently mean log10*x, and a
   * wrong answer that looks settled is worse than a refusal naming the
   * reason. */
  CHECK_REFUSED(cst_math_simplify(k, "foo(x)"), "not a function");
  CHECK_REFUSED(cst_math_simplify(k, "log10(x)"), "not a function");
  CHECK_REFUSED(cst_math_simplify(k, "sinh(x)"), "not a function");
  /* ... but a *single* letter is the notation for a product, not a call:
   * x(x+1) is a factored polynomial, and 2(x+1) and (x+1)(x-1) already worked.
   * Refusing only this one spelling was friction that bought nothing —
   * log10 and sinh are compound names, which the check still catches. The
   * ambiguity is real (f(x) could be a function application) and is pinned
   * below as a deliberate choice rather than left to chance. */
  CHECK_TEXT(cst_math_simplify(k, "x(x+1)"), "x^2 + x");
  CHECK_TEXT(cst_math_simplify(k, "2x(x+1)"), "2*x^2 + 2*x");
  CHECK_TEXT(cst_math_simplify(k, "x(x+1)(x-1)"), "x^3 - x");
  CHECK_TEXT(cst_math_simplify(k, "a(b+c)"), "a*b + a*c");
  /* Variables are ordered by NAME, so f comes before x. The old expectation
   * `x*f` encoded the order of first appearance instead, which made one
   * function print two ways depending on how it was written. */
  CHECK_TEXT(cst_math_simplify(k, "f(x)"), "f*x");
  /* the point of the name order: both spellings give the same text */
  CHECK_TEXT(cst_math_simplify(k, "x*f"), "f*x");
  CHECK_TEXT(cst_math_simplify(k, "u+v"), "u + v");
  CHECK_TEXT(cst_math_simplify(k, "v+u"), "u + v");
  /* log and lg are the natural logarithm, as people write it */
  CHECK_TEXT(cst_math_simplify(k, "log(x)"), "ln(x)");
  CHECK_TEXT(cst_math_simplify(k, "lg(x)"), "ln(x)");
  /* a bare name is still a variable: no parens, no call */
  CHECK_TEXT(cst_math_simplify(k, "x*foo"), "foo*x");
  CHECK_TEXT(cst_math_simplify(k, "foo*x"), "foo*x");

  /* ---- a radical is x^(1/2), not an opaque atom ----
   * Keeping sqrt(x) as a function atom made it a different symbol from
   * x^(1/2): the quotient could not cancel, and d/dx x^(-1/2) came back as a
   * nested fraction nothing could flatten. */
  CHECK_TEXT(cst_math_simplify(k, "sqrt(x)/sqrt(x)"), "1");
  CHECK_TEXT(cst_math_simplify(k, "sqrt(x^2 + 1)"), "sqrt(x^2 + 1)");
  CHECK_TEXT(cst_math_simplify(k, "sqrt(4)"), "2");
  /* Multiplication of a reciprocal is symmetric: these two are the same
   * expression and used to give "x*1/x" and "1" depending on the order. */
  CHECK_TEXT(cst_math_simplify(k, "x*1/x"), "1");
  /* Folding the quotient hides the divisor, so the restriction it implied is
   * reported — same contract as an explicit cancellation. (Checked without
   * CHECK_HAS: cst_math_conditions returns the kernel's own buffer, not an
   * allocation the caller owns.) */
  CHECK_TEXT(cst_math_simplify(k, "1/x*x"), "1");
  ok(strstr(cst_math_conditions(k), "x != 0") != NULL,
     "contains x != 0", cst_math_conditions(k));
  CHECK_TEXT(cst_math_simplify(k, "1/(2*x^2)"), "1/(2*x^2)");
  CHECK_TEXT(cst_math_simplify(k, "3/(2*x^3)"), "3/(2*x^3)");

  /* ---- d/dx of a fractional power ---- */
  CHECK_TEXT(cst_math_diff(k, "x^(-1/2)", "x"), "-1/(2*sqrt(x)^3)");
  CHECK_TEXT(cst_math_diff(k, "sqrt(x)", "x"), "1/(2*sqrt(x))");
  CHECK_TEXT(cst_math_diff(k, "1/x^2", "x"), "-2/x^3");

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
  /* ---- abs: the sign, with the hole published ----
   * d/dx|g| = g/|g| * g'. This used to refuse; the refusal was a capability
   * gap, not a fact about |x|. The restriction matters: |x| has no derivative
   * at 0, and an answer of x/abs(x) quoted without "x != 0" invites a
   * derivation to treat it as differentiable there. */
  CHECK_TEXT(cst_math_diff(k, "abs(x)", "x"), "x/abs(x)");
  /* cst_math_conditions() hands back the kernel's own buffer, not a copy, so
   * it must be compared, never freed. */
  CHECK_TEXT(strdup(cst_math_conditions(k)), "x != 0");
  /* Chain rule through a composite argument, and both roots named. */
  CHECK_TEXT(cst_math_diff(k, "abs(x^2-1)", "x"),
             "2*x*(x^2 - 1)/abs(x^2 - 1)");
  CHECK_TEXT(strdup(cst_math_conditions(k)), "x != 1 and x != -1");
  /* A non-polynomial argument: no restriction is claimed, because this kernel
   * cannot express one — silence is not the same as "no restriction". */
  CHECK_TEXT(cst_math_diff(k, "abs(sin(x))", "x"),
             "cos(x)*sin(x)/abs(sin(x))");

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
  CHECK_HAS(cst_math_integrate_text(k, "1/x", "x"), "ln(abs(x))");
  CHECK_HAS(cst_math_integrate_text(k, "1/(x+1)", "x"), "ln(abs(x + 1))");
  CHECK_HAS(cst_math_integrate_text(k, "ln(x)", "x"), "x*ln(x) - x");
  /* the constant is always named, never silently dropped */
  CHECK_HAS(cst_math_integrate_text(k, "x", "x"), "+ C");
  /* a linear argument is the one substitution the kernel does exactly:
   * ∫f(ax+b) = F(ax+b)/a. It used to be refused outright as "needs
   * substitution", which was wrong about the maths — dividing by a is exact.
   * A nonlinear argument still is refused, by name. */
  CHECK_HAS(cst_math_integrate_text(k, "sin(2*x)", "x"), "-1/2*cos(2*x)");
  CHECK_HAS(cst_math_integrate_text(k, "cos(3*x)", "x"), "1/3*sin(3*x)");
  CHECK_HAS(cst_math_integrate_text(k, "sin(2*x+1)", "x"), "-1/2*cos(2*x + 1)");
  CHECK_HAS(cst_math_integrate_text(k, "cos(x/2)", "x"), "2*sin(1/2*x)");
  CHECK_HAS(cst_math_integrate_text(k, "exp(2*x)", "x"), "1/2*exp(2*x)");
  CHECK_REFUSED(cst_math_integrate_text(k, "sin(x^2)", "x"), "linear");

  /* ---- ∫tan is -ln|cos|, not -ln(cos) ----
   * -ln(cos u) differentiates back to tan u only where cos u > 0; on the
   * intervals where cos u < 0 the true antiderivative is -ln(-cos u). The abs
   * form is valid on every interval tan is, so it needs no domain note and no
   * footnote — it is simply the right answer. This was the one place the
   * kernel answered with an expression that held on part of the line only. */
  CHECK_HAS(cst_math_integrate_text(k, "tan(x)", "x"), "-ln(abs(cos(x)))");
  CHECK_HAS(cst_math_integrate_text(k, "tan(2*x)", "x"),
            "-1/2*ln(abs(cos(2*x)))");
  /* and it evaluates where the plain log refused: cos(3.4) < 0 there */
  {
    long double v = 0;
    ok(cst_math_eval_num(k, "-ln(abs(cos(x)))", "x=3.4", &v) == 0,
       "ln|cos| evaluates across the pole of tan", "x=3.4");
    ok(cst_math_eval_num(k, "-ln(cos(x))", "x=3.4", &v) != 0,
       "ln(cos) refuses there", "x=3.4");
  }

  /* ---- exponential derivative and antiderivative ----
   * e^x is spelled as a base with a symbolic exponent, so the power branch
   * used to refuse it as "a non-integer power": the most common exponential
   * derivative and integral were both missing, and the refusal named the
   * wrong reason. The base has to be provably positive (e, or a positive
   * constant that is not 1), or the formula is real on half the line only —
   * (-2)^x is not a real function, and a = 1 gives x, not a^x/ln(1). */
  CHECK_HAS(cst_math_diff(k, "e^x", "x"), "e^(x)");
  CHECK_HAS(cst_math_diff(k, "2^x", "x"), "2^(x)*ln(2)");
  CHECK_HAS(cst_math_diff(k, "e^(2*x)", "x"), "2*e^(2*x)");
  CHECK_HAS(cst_math_diff(k, "e^(-x)", "x"), "-e^(-x)");
  /* ln(e) is exactly 1, so the printed derivative is e^(x), not e^(x)*ln(e) */
  CHECK_TEXT(cst_math_simplify(k, "ln(e)"), "1");
  /* the base must be positive and not 1, and u must be linear */
  CHECK_REFUSED(cst_math_diff(k, "(-2)^x", "x"), "positive");
  CHECK_REFUSED(cst_math_diff(k, "x^x", "x"), "u > 0");
  CHECK_HAS(cst_math_integrate_text(k, "e^x", "x"), "e^(x)");
  CHECK_HAS(cst_math_integrate_text(k, "2^x", "x"), "2^(x)/ln(2)");
  CHECK_HAS(cst_math_integrate_text(k, "e^(2*x)", "x"), "1/2*e^(2*x)");
  CHECK_HAS(cst_math_integrate_text(k, "e^(-x)", "x"), "-e^(-x)");
  CHECK_REFUSED(cst_math_integrate_text(k, "1^x", "x"), "not 1");
  CHECK_REFUSED(cst_math_integrate_text(k, "e^(x^2)", "x"), "linear");

  /* ---- 1/x^k integrates: one spelling, one verdict ----
   * The shape reached partial fractions, which refuses repeated linear
   * factors, so 1/x^2 was refused while x^(-2) — the same integral — was
   * accepted. Both go through the power rule now, and the pole is still
   * published: an antiderivative that hides x != 0 would let a derivation
   * cross it. */
  CHECK_HAS(cst_math_integrate_text(k, "1/x^2", "x"), "-1/x");
  CHECK_HAS(cst_math_integrate_text(k, "x^(-2)", "x"), "-1/x");
  CHECK_HAS(cst_math_integrate_text(k, "1/x^3", "x"), "-1/(2*x^2)");
  /* the domain travels beside the answer, not inside it */
  CHECK_TEXT(strdup(cst_math_conditions(k)), "x != 0");
  /* a linear base with a slope carries 1/slope */
  CHECK_HAS(cst_math_integrate_text(k, "1/(x+1)^2", "x"), "-1/(x + 1)");
  CHECK_HAS(cst_math_integrate_text(k, "1/(2*x+1)^2", "x"), "1/(4*x + 2)");

  /* ---- one round of by parts, LIATE choosing u ----
   * The remaining integral has to be a table entry: the recursion is allowed
   * once, so every one of these is finished by the ordinary path. */
  CHECK_HAS(cst_math_integrate_text(k, "x*exp(x)", "x"), "x*exp(x) - exp(x)");
  CHECK_HAS(cst_math_integrate_text(k, "x*sin(x)", "x"), "-x*cos(x) + sin(x)");
  CHECK_HAS(cst_math_integrate_text(k, "x*cos(x)", "x"), "x*sin(x) + cos(x)");
  /* logarithmic outranks algebraic, so u = ln(x) */
  CHECK_HAS(cst_math_integrate_text(k, "x*ln(x)", "x"),
            "1/2*x^2*ln(x) - 1/4*x^2");
  /* What one round cannot reach is refused by name, never iterated:
   * x^2*e^x needs two rounds, e^x*sin(x) needs the reappearance trick. */
  CHECK_REFUSED(cst_math_integrate_text(k, "x^2*exp(x)", "x"),
                "integration by parts");
  CHECK_REFUSED(cst_math_integrate_text(k, "exp(x)*sin(x)", "x"),
                "integration by parts");
  /* x*atan(x) used to be refused here. It was not out of reach: by parts
   * reaches x^2/(2(1+x^2)), the second round could not see it as a rational
   * function because up_rational had no product rule, and partial fractions
   * could have finished it. That is a stated limit that got fixed, so this
   * line now protects the answer instead of the excuse. */
  CHECK_HAS(cst_math_integrate_text(k, "x*atan(x)", "x"),
            "1/2*x^2*atan(x) - 1/2*x + 1/2*atan(x)");
  /* The sub-problem that made it work, stated on its own. */
  CHECK_HAS(cst_math_integrate_text(k, "1/2*x^2/(x^2+1)", "x"),
            "1/2*x - 1/2*atan(x)");

  /* ---- partial fractions ----
   * A proper rational function splits into logs and arctans against exact
   * coefficients; every answer is still checked by differentiating back. */
  CHECK_TEXT(cst_math_integrate_text(k, "1/(x^2+1)", "x"),
             "atan(x)  (+ C, dropped: any constant differentiates away)");
  /* A non-monic quadratic carries its leading coefficient. 2x^2+2 is
   * 2*((x)^2+1), so the arctan coefficient is 1/(a*sqrt(s)) = 1/2, and the log
   * coefficient is B/(2a) = 1/4. Not storing a made both too large by a
   * factor of a; the differentiate-back check turned that into a refusal
   * instead of a wrong answer, which is how this was found. */
  CHECK_HAS(cst_math_integrate_text(k, "1/(2*x^2+2)", "x"), "1/2*atan(x)");
  CHECK_HAS(cst_math_integrate_text(k, "2/(2*x^2+2)", "x"), "atan(x)");
  CHECK_HAS(cst_math_integrate_text(k, "x/(2*x^2+2)", "x"), "1/4*ln(x^2 + 1)");
  CHECK_HAS(cst_math_integrate_text(k, "1/(3*x^2+3)", "x"), "1/3*atan(x)");
  CHECK_HAS(cst_math_integrate_text(k, "1/(x^2-1)", "x"), "ln(abs(x - 1))");
  /* The poles travel as a domain restriction: the answer no longer shows the
   * denominator, so dropping them would silently widen where it holds. */
  free(cst_math_integrate_text(k, "1/(x^2-1)", "x"));
  ok(strstr(cst_math_conditions(k), "x != 1") != NULL,
     "integral of 1/(x^2-1) reports x != 1", cst_math_conditions(k));
  ok(strstr(cst_math_conditions(k), "x != -1") != NULL,
     "integral of 1/(x^2-1) reports x != -1", cst_math_conditions(k));
  /* numerator is the derivative of the quadratic: pure log, no arctan */
  CHECK_HAS(cst_math_integrate_text(k, "x/(x^2+1)", "x"), "ln(x^2 + 1)");
  /* a^2 = 4 scales the arctan argument */
  CHECK_HAS(cst_math_integrate_text(k, "1/(x^2+4)", "x"), "atan(1/2*x)");
  /* deg(num) >= deg(den): the polynomial part is divided out first */
  CHECK_HAS(cst_math_integrate_text(k, "x^2/(x^2+1)", "x"), "x - atan(x)");
  /* Refusals name the shape: repeated factor, irrational pole, and a quartic
   * that is neither all-linear nor linear-times-one-quadratic. `1/(x-1)^2` is
   * NOT in this list any more: a repeated linear factor under a constant
   * numerator is the power rule, and it is answered. The same factor written
   * as an expanded quadratic still needs a decomposition the kernel does not
   * do, and still refuses by name. */
  CHECK_REFUSED(cst_math_integrate_text(k, "1/(x^2+2*x+1)", "x"),
                "repeated linear factor");
  CHECK_REFUSED(cst_math_integrate_text(k, "1/(x^2-2)", "x"), "irrational");
  CHECK_REFUSED(cst_math_integrate_text(k, "1/(x^4+x+1)", "x"),
                "does not factor it");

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
  /* Nothing rational and D > 0 but irrational: the closed form exists and is
   * a nested radical, which this kernel cannot simplify. Named, not guessed. */
  CHECK_HAS(cst_math_solve_text(k, "x^3 + x + 1 = 0", "x"), "nested radical");
  /* Three real roots (D < 0): casus irreducibilis, refused by name. */
  CHECK_HAS(cst_math_solve_text(k, "x^3 - 3*x + 1 = 0", "x"),
            "casus irreducibilis");
  /* D > 0 and a perfect square of a rational: the one exact Cardano case. */
  CHECK_HAS(cst_math_solve_text(k, "x^3 - 6*x - 6 = 0", "x"),
            "x = 2^(1/3) + 4^(1/3)");
  /* The check is an exact rational identity, not a sample. */
  CHECK_HAS(cst_math_solve_text(k, "x^3 - 6*x - 6 = 0", "x"),
            "u^3 + v^3 = -q and (u*v)^3 = -p^3/27");
  /* p = 0: a vanishing radicand is a zero term, not `0^(1/3)`. */
  CHECK_HAS(cst_math_solve_text(k, "x^3 - 2 = 0", "x"), "x = 2^(1/3)");
  /* A negative radicand keeps its sign outside the cube root. */
  CHECK_HAS(cst_math_solve_text(k, "x^3 + 6*x + 2 = 0", "x"),
            "x = 2^(1/3) - 4^(1/3)");
  /* Roots do not depend on scaling: the same equation with a rescaled leading
   * coefficient must give the same answer, not a "search space too large"
   * refusal. That refusal was correct about the search and wrong about the
   * equation, so the fix was monic normalisation, not a bigger bound. */
  CHECK_HAS(cst_math_solve_text(k, "1000000*x^3 - 6000000*x - 6000000 = 0",
                                "x"),
            "x = 2^(1/3) + 4^(1/3)");

  /* ---- biquadratic: degree 4 in x, quadratic in y = x^2 ----
   * Four rational roots, all checked by substitution. */
  CHECK_HAS(cst_math_solve_text(k, "x^4 - 5*x^2 + 4 = 0", "x"),
            "x = -2 or -1 or 1 or 2");
  CHECK_HAS(cst_math_solve_text(k, "x^4 - 5*x^2 + 4 = 0", "x"), "biquadratic");
  /* A negative y root is an empty branch, not a reason to refuse the other
   * one: x^4 = 16 is x = +/-2 with x^2 = -4 named as empty. */
  CHECK_HAS(cst_math_solve_text(k, "x^4 = 16", "x"), "x = -2 or 2");
  CHECK_HAS(cst_math_solve_text(k, "x^4 = 16", "x"), "no real x satisfies");
  CHECK_HAS(cst_math_solve_text(k, "x^4 + 5*x^2 + 4 = 0", "x"),
            "no real solution");
  /* A non-square y root stays an exact surd, never a decimal. */
  CHECK_HAS(cst_math_solve_text(k, "x^4 - 5*x^2 + 6 = 0", "x"),
            "x = -sqrt(3) or -sqrt(2) or sqrt(2) or sqrt(3)");
  /* A non-square discriminant in y would need nested radicals: refused, and
   * the refusal names that instead of pretending the shape was wrong. */
  CHECK_HAS(cst_math_solve_text(k, "x^4 - x^2 - 1 = 0", "x"),
            "nested radicals");
  /* Degree 6 is not biquadratic: only even powers, but cubic in y. */
  CHECK_HAS(cst_math_solve_text(k, "x^6 - x^3 + 2 = 0", "x"), "degree 6");
  /* An odd power survives: the substitution must not be applied at all. */
  CHECK_HAS(cst_math_solve_text(k, "x^4 - 5*x + 4 = 0", "x"), "degree 4");

  /* ---- LaTeX: the display copy of the same tree ----
   * Exact text, because KaTeX either gets a well-formed string or shows a red
   * error: there is no "close enough" here. */
  CHECK_TEXT(cst_math_to_latex(k, "(x+1)^2"), "x^{2} + 2x + 1");
  /* A rational power base keeps its parentheses: 2/3^(1/3) would parse back
   * as 2/(3^(1/3)), a different number. The case deliberately does not fold —
   * (2/3)^(1/3) has no rational value — or the exact-root rule would answer
   * first and this printer rule would never run. */
  CHECK_TEXT(cst_math_simplify(k, "(2/3)^(1/3)"), "(2/3)^(1/3)");
  CHECK_TEXT(cst_math_to_latex(k, "(2/3)^(1/3)"),
             "\\left(\\frac{2}{3}\\right)^{\\frac{1}{3}}");
  /* ---- exact roots of rational bases ----
   * The rationals are closed under exact roots, so 27/8 now folds the same way
   * 8 did. Keeping the non-folding cases alongside is what makes the fold a
   * decision rather than a rounding: 26^(1/3) and (1/2)^(3/2) stay. */
  CHECK_TEXT(cst_math_simplify(k, "(27/8)^(1/3)"), "3/2");
  CHECK_TEXT(cst_math_simplify(k, "(8/27)^(1/3)"), "2/3");
  CHECK_TEXT(cst_math_simplify(k, "(16/81)^(1/4)"), "2/3");
  CHECK_TEXT(cst_math_simplify(k, "(9/4)^(3/2)"), "27/8");
  CHECK_TEXT(cst_math_simplify(k, "(27/8)^(-1/3)"), "2/3");
  CHECK_TEXT(cst_math_simplify(k, "26^(1/3)"), "26^(1/3)");
  CHECK_TEXT(cst_math_simplify(k, "(1/2)^(3/2)"), "(1/2)^(3/2)");
  CHECK_HAS(cst_math_eval_text(k, "(27/8)^(1/3)", "x=1"), "exact: 3/2");
  CHECK_TEXT(cst_math_to_latex(k, "1/3*x^2"), "\\frac{1}{3}x^{2}");
  CHECK_TEXT(cst_math_to_latex(k, "1/(x+1)"), "\\frac{1}{x + 1}");
  CHECK_TEXT(cst_math_to_latex(k, "sqrt(x)"), "\\sqrt{x}");
  CHECK_TEXT(cst_math_to_latex(k, "abs(x)"), "\\left|x\\right|");
  /* min and max are the |.| identities, so their LaTeX is the |.| form.
   * Asserted here rather than in cases.txt because '|' is that file's field
   * separator. */
  CHECK_TEXT(cst_math_to_latex(k, "min(x,y)"),
             "\\frac{1}{2}x + \\frac{1}{2}y - \\frac{1}{2}\\left|x - y\\right|");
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

  /* ---- a negative exponent keeps its sign through the canonical form ----
   * The parser peeled the minus off ex_num so the integer path could see the
   * magnitude, then stored that magnitude as the exponent: e^(-x) came back as
   * e^(x) and evaluated to 2.718 instead of 0.368. A wrong answer that looks
   * settled is the failure this kernel exists to prevent, so both the printed
   * form and the value are pinned here. */
  CHECK_TEXT(cst_math_simplify(k, "e^(-x)"), "e^(-x)");
  CHECK_TEXT(cst_math_simplify(k, "2^(-x)"), "2^(-x)");
  CHECK_TEXT(cst_math_simplify(k, "e^(-x^2)"), "e^(-x^2)");
  {
    long double v = 0;
    ok(cst_math_eval_num(k, "e^(-x)", "x=1", &v) == 0 && fabsl(v - 0.36787944117L) < 1e-9L,
       "e^-x evaluates to 1/e", "e^(-x) at x=1");
    ok(cst_math_eval_num(k, "2^(-x)", "x=1", &v) == 0 && fabsl(v - 0.5L) < 1e-12L,
       "2^-x evaluates to 1/2", "2^(-x) at x=1");
    ok(cst_math_eval_num(k, "e^(-x^2)", "x=1", &v) == 0 &&
           fabsl(v - 0.36787944117L) < 1e-9L,
       "e^-x^2 evaluates to 1/e", "e^(-x^2) at x=1");
  }
  /* the LaTeX and MathML printers read the same node, so the sign is there too */
  CHECK_TEXT(cst_math_to_latex(k, "e^(-x)"), "e^{-x}");
  CHECK_TEXT(cst_math_to_latex(k, "2^(-x)"), "2^{-x}");

  /* ---- implicit multiplication binds like '*', left to right ----
   * It used to be a tighter unary loop, so "1/2 x" parsed as 1/(2x): the
   * kernel divided by x where the writer multiplied by it. Nothing about the
   * answer looks wrong afterwards, which is what made it worth a test. */
  CHECK_TEXT(cst_math_simplify(k, "1/2 x"), "1/2*x");
  CHECK_TEXT(cst_math_simplify(k, "1/2*x"), "1/2*x");
  CHECK_TEXT(cst_math_simplify(k, "x/2"), "1/2*x");
  CHECK_TEXT(cst_math_simplify(k, "8/2x"), "4*x");
  CHECK_TEXT(cst_math_simplify(k, "6/2/3"), "1");
  CHECK_TEXT(cst_math_simplify(k, "3(x+1)"), "3*x + 3");
  CHECK_TEXT(cst_math_simplify(k, "2 sin(x)"), "2*sin(x)");
  CHECK_TEXT(cst_math_simplify(k, "2^100 mod 1000"), "376");

  /* ---- ordinary notation, accepted as people write it ---- */
  /* |x| is abs(x); the argument may be a sum, which is the reason the bar is
   * parsed by its own small loop rather than as one primary */
  CHECK_TEXT(cst_math_simplify(k, "|x|"), "abs(x)");
  CHECK_TEXT(cst_math_simplify(k, "|x-1|"), "abs(x - 1)");
  CHECK_TEXT(cst_math_simplify(k, "|2x|"), "abs(2*x)");
  CHECK_TEXT(cst_math_simplify(k, "|x+1|*2"), "2*abs(x + 1)");
  /* superscripts and the Python habit */
  CHECK_TEXT(cst_math_simplify(k, "x²"), "x^2");
  CHECK_TEXT(cst_math_simplify(k, "x³"), "x^3");
  CHECK_TEXT(cst_math_simplify(k, "2x²"), "2*x^2");
  CHECK_TEXT(cst_math_simplify(k, "x⁻¹"), "1/x");
  CHECK_TEXT(cst_math_simplify(k, "x**2"), "x^2");
  CHECK_TEXT(cst_math_simplify(k, "x²³"), "x^23");
  CHECK_TEXT(cst_math_simplify(k, "x⁴"), "x^4");
  /* symbols that a document or a phone keyboard produces: each has exactly one
   * reading, so they are translated before the parse rather than refused */
  CHECK_TEXT(cst_math_simplify(k, "2−1"), "1");      /* U+2212 minus */
  CHECK_TEXT(cst_math_simplify(k, "2×3"), "6");      /* U+00D7 */
  CHECK_TEXT(cst_math_simplify(k, "6÷2"), "3");      /* U+00F7 */
  CHECK_TEXT(cst_math_simplify(k, "x·y"), "x*y");    /* U+00B7 */
  CHECK_TEXT(cst_math_simplify(k, "2⋅3"), "6");      /* U+22C5 */
  CHECK_TEXT(cst_math_simplify(k, "π"), "pi");
  CHECK_TEXT(cst_math_simplify(k, "2π"), "2*pi");
  CHECK_TEXT(cst_math_simplify(k, "cos π"), "-1");   /* exact, not 1.2e-16 */
  CHECK_TEXT(cst_math_simplify(k, "√9"), "3");
  CHECK_TEXT(cst_math_simplify(k, "√(x+1)"), "sqrt(x + 1)");
  /* the space after √ matters: √x² is sqrt(x^2), not sqrt(x)^2 */
  CHECK_TEXT(cst_math_simplify(k, "√x²"), "sqrt(x^2)");
  /* braces group exactly like parentheses — LaTeX input pasted in */
  CHECK_TEXT(cst_math_simplify(k, "(x+1)^{2}"), "x^2 + 2*x + 1");
  CHECK_TEXT(cst_math_simplify(k, "x^{2}+1"), "x^2 + 1");
  CHECK_TEXT(cst_math_simplify(k, "x^{-1}"), "1/x");
  /* sin x without parentheses; the argument is a power, so sin x^2 is
   * sin(x^2) and sin x + 1 is sin(x) + 1 — the conventional reading */
  CHECK_TEXT(cst_math_simplify(k, "sin x"), "sin(x)");
  CHECK_TEXT(cst_math_simplify(k, "sin x^2"), "sin(x^2)");
  CHECK_TEXT(cst_math_simplify(k, "sin x + 1"), "sin(x) + 1");
  CHECK_TEXT(cst_math_simplify(k, "ln x"), "ln(x)");
  CHECK_TEXT(cst_math_simplify(k, "sqrt 2"), "sqrt(2)");
  /* the no-paren argument runs over the adjacent factors, which is how it is
   * written: sin 2x is sin(2x), not sin(2)*x. It stops at an operator and at
   * another function name, so sin x + 1 and sin x cos x still mean what they
   * look like. Reading sin 2x as sin(2)*x was a wrong answer that printed as
   * a perfectly ordinary expression. */
  CHECK_TEXT(cst_math_simplify(k, "sin 2x"), "sin(2*x)");
  CHECK_TEXT(cst_math_simplify(k, "2 sin 2x"), "2*sin(2*x)");
  CHECK_TEXT(cst_math_simplify(k, "ln 2x"), "ln(2*x)");
  CHECK_TEXT(cst_math_simplify(k, "cos 2x + 1"), "cos(2*x) + 1");
  CHECK_TEXT(cst_math_simplify(k, "sin x cos x"), "cos(x)*sin(x)");
  /* sin 2pi is 0 exactly: the bare argument is 2*pi, and the pi table fires */
  CHECK_TEXT(cst_math_simplify(k, "sin 2pi"), "0");
  /* sin^2(x) is (sin x)^2 */
  CHECK_TEXT(cst_math_simplify(k, "sin^2(x)"), "sin(x)^2");
  CHECK_TEXT(cst_math_simplify(k, "sin^2 x"), "sin(x)^2");
  /* a bar attached to a following factor is not supported; refusing beats
   * guessing whether it means 2*|x| or a nested bar */
  CHECK_REFUSED(cst_math_simplify(k, "2|x|"), "trailing input");
  /* two numbers separated by a space are not a product: "1 000" is a thousands
   * separator, and reading it as 1*000 answered 0 — a wrong value in a form
   * that looks like an ordinary simplification. There is no reading of it this
   * kernel can justify, so it is refused. `2x` and `2(x+1)` are unaffected. */
  CHECK_REFUSED(cst_math_simplify(k, "1 000"), "only a space between them");
  CHECK_REFUSED(cst_math_simplify(k, "12 34"), "only a space between them");
  CHECK_TEXT(cst_math_simplify(k, "2x"), "2*x");
  CHECK_TEXT(cst_math_simplify(k, "2 sin x"), "2*sin(x)");

  /* ---- a denominator is simplified before it is used ----
   * The numerator was combined after poly_from_node but the divisor was not,
   * so a constant written as anything but a literal — 2-1, x-x+1 — stayed a
   * multi-term polynomial, missed the constant-divisor branch, and survived as
   * an opaque atom printed verbatim: "1/1". Not a wrong answer, but one that
   * makes the reader redo a step the kernel was supposed to have done. */
  CHECK_TEXT(cst_math_simplify(k, "1/(2-1)"), "1");
  CHECK_TEXT(cst_math_simplify(k, "(x+1)/(3-2)"), "x + 1");
  CHECK_TEXT(cst_math_simplify(k, "1/(x-x+1)"), "1");
  /* a divisor that combines away to nothing has no value anywhere, so 0/0 is
   * refused rather than answered 0 by the "0 over anything is 0" rule */
  CHECK_REFUSED(cst_math_simplify(k, "1/(x-x)"), "division by zero");
  CHECK_REFUSED(cst_math_simplify(k, "0/0"), "division by zero");
  /* zero over a real divisor is still zero */
  CHECK_TEXT(cst_math_simplify(k, "0/x"), "0");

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
