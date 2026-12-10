/* Small exact/numeric math kernel: what lets the agent re-check its own
 * derivation instead of trusting that it "looks right".
 *
 * Rules, in the order they matter:
 *
 * 1. Never invent an answer. Whatever this file cannot do exactly (degree 3+
 *    solving, integration, a coefficient that outgrows 128 bits) returns
 *    NULL plus a cst_math_error() naming the reason, so the caller falls back
 *    to the numeric path or marks the step unverified. A prettified wrong
 *    answer would be worse than no answer: the kernel exists to be the part
 *    that cannot lie about a derivation.
 * 2. Exactness first. Coeffs are __int128 rationals: 0.1 is 1/10, not the
 *    nearest double, and overflow is detected and reported, never rounded.
 * 3. The canonical form is what makes equivalence decidable. Two expressions
 *    are identical iff their expanded, like-term-combined forms print the
 *    same. When that is inconclusive the numeric sampler reports the worst
 *    deviation it saw — a number, not a yes/no it cannot back up.
 *
 * Trees are immutable and owned by the kernel's arena, freed in one go by
 * cst_math_free(); rewrites build new nodes, so a subtree is safely shared.
 */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <ctype.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cst_i128.h"
#include "cst_math.h"
#include "cst_util.h"

/* The 128-bit type is cst_i128 from cst_i128.h, not __int128: the same kernel
 * also has to build for the 32-bit guest the browser demo runs, and no 32-bit
 * compiler has __int128. All arithmetic below goes through that header's
 * functions so the software implementation can be checked against the native
 * one (tests/i128_equiv.sh). */
typedef cst_i128 i128;
typedef cst_u128 u128;

#define MAX_VARS 16
#define MAX_NAME 32
#define MAX_DEPTH 64
#define MAX_TERMS 4096
#define MAX_UPOLY_DEG 64
#define NUM_SAMPLES 7
#define MAX_INT_EXP 4096

/* ---------- exact rationals ---------- */

typedef struct {
  i128 n, d; /* d > 0, gcd(|n|,d) == 1, and n == 0 implies d == 1 */
} rat_t;

/** A rational from two parts. Named rather than braced because i128 is a
 *  struct on 32-bit targets: a two-element brace list is a brace-elision
 *  warning there and a compile error under -Werror. Declared here because
 *  the constructors below use it before the definition. */
static rat_t rat_make(i128 n, i128 d);

static i128 i128_abs(i128 a) { return cst_i128_abs(a); }

static i128 i128_gcd(i128 a, i128 b) {
  a = i128_abs(a);
  b = i128_abs(b);
  while (!cst_i128_is_zero(b)) {
    i128 t = cst_i128_mod(a, b);
    a = b;
    b = t;
  }
  return a;
}

static int i128_mul(i128 a, i128 b, i128 *out) {
  /* The bound is what makes this exact rather than merely wide: a coefficient
   * of 2^127 or more has no representable sign, so the caller is told the
   * product does not fit instead of being handed a wrapped value. */
  return cst_i128_mul(a, b, out);
}

static int i128_add(i128 a, i128 b, i128 *out) {
  return cst_i128_add(a, b, out);
}

static int i128_sqrt(i128 v, i128 *out) {
  const i128 one = cst_i128_from_int(1);
  const i128 two = cst_i128_from_int(2);

  if (cst_i128_is_neg(v))
    return -1;
  if (cst_i128_cmp(v, two) < 0) {
    *out = v;
    return 0;
  }

  /* Integer Newton: g <- (g + x/g)/2 while g > x/g. The average matters --
   * using (x + g)/2 instead does not decrease monotonically and the loop never
   * ends, which is exactly how the first version of this rewrite hung.
   *
   * The iteration count is bounded because a guard is cheaper than trusting
   * the convergence proof at 2 a.m.; 200 passes is far more than the ~127
   * that the worst case needs. */
  i128 x = v, g = v;
  for (int guard = 0; guard < 200; guard++) {
    i128 q = cst_i128_div(x, g);
    if (cst_i128_cmp(g, q) <= 0)
      break; /* g <= x/g, i.e. g^2 <= x: at or below the floor of the root */
    i128 sum;
    if (cst_i128_add(g, q, &sum) != 0)
      break;
    g = cst_i128_div(sum, two);
  }

  /* Now g^2 <= x. Walk up while (g+1)^2 <= x; a product that does not fit is
   * certainly larger than x, which ends the walk. */
  for (;;) {
    i128 g1, sq1;
    if (cst_i128_add(g, one, &g1) != 0)
      break;
    if (cst_i128_mul(g1, g1, &sq1) != 0 || cst_i128_cmp(sq1, x) > 0)
      break;
    g = g1;
  }

  *out = g;
  return 0;
}

/* floor(v ** (1/k)) for v >= 0, exact integer arithmetic. Returns -1 when the
 * input is out of range, 0 on success. Used to fold 8^(1/3) to 2 and 4^(1/2) to
 * 2 - the kernel already did the second through sqrt(), and the inconsistency
 * (one spelling folds, the other does not) was the bug.
 *
 * Bisection rather than Newton. Newton is fewer steps, but every version of it
 * written here had a termination argument that needed checking (a fused loop
 * that could fail to descend, then a downward walk that decremented one at a
 * time from wherever Newton stopped). Bisection over a bounded range ends after
 * exactly 101 steps no matter what, and "the invariant is g^k <= x < hi^k" is
 * easy to see is maintained. This runs once per root extraction, not per
 * sample, so the step count is not the thing to optimise.
 *
 * The upper bound is 2^101: the input is capped at 2^100, and any g with
 * g^k <= 2^100 has g <= 2^100, so 2^101 is certainly above the answer. */
static int i128_nth_root(i128 v, int k, i128 *out) {
  if (k <= 0)
    return -1;
  if (k == 2)
    return i128_sqrt(v, out);
  if (cst_i128_is_neg(v) || cst_i128_cmp(v, cst_i128_pow2(100)) > 0)
    return -1; /* capped so the power test below cannot leave the type */
  if (cst_i128_cmp(v, cst_i128_from_int(2)) < 0) {
    *out = v;
    return 0;
  }

  const i128 one = cst_i128_from_int(1);

  /* True when g^k <= v. A product that overflows is certainly larger than the
   * capped v, so overflow reads as "too big" rather than as an error. */
  /* lo^k <= v always; hi^k > v always. */
  i128 lo = cst_i128_from_int(0), hi = cst_i128_pow2(101);

  for (int step = 0; step < 128; step++) {
    i128 mid, sum, p = one;
    int over = 0;

    if (cst_i128_add(hi, lo, &sum) != 0)
      break;
    mid = cst_i128_div(sum, cst_i128_from_int(2));

    /* mid^k, stopping early once it provably exceeds v. */
    for (int i = 0; i < k; i++) {
      if (cst_i128_mul(p, mid, &p) != 0) {
        over = 1;
        break;
      }
    }

    if (over || cst_i128_cmp(p, v) > 0) {
      hi = mid; /* mid^k > v: the answer is below mid */
    } else {
      lo = mid; /* mid^k <= v: mid is a candidate, look higher */
    }

    /* Adjacent integers: lo is the floor. */
    i128 next;
    if (cst_i128_add(lo, one, &next) == 0 && cst_i128_cmp(next, hi) >= 0)
      break;
  }

  *out = lo;
  return 0;
}

/* Forward: the helpers below run before the rational arithmetic itself. */
static void rat_norm(rat_t *r, i128 n, i128 d);
static int rat_mul(rat_t a, rat_t b, rat_t *out);

/* Exact q-th root of a non-negative rational, when one exists: 27/8 -> 3/2.
 *
 * The power-folding paths only ever looked at an integer base (coef.d == 1),
 * so 8^(1/3) folded to 2 while (27/8)^(1/3) — the same number written with a
 * fraction — stayed an opaque atom. That asymmetry was not a missing special
 * case: the rationals are closed under exact roots, so the test belongs on
 * numerator and denominator separately.
 *
 * A negative base is rejected here rather than folded with its sign pulled
 * out: the evaluator refuses a negative base with a fractional exponent, and
 * an answer the kernel cannot evaluate is not one it should print. Cardano
 * pulls the sign out itself, deliberately, before calling. */
static int rat_exact_root(rat_t base, i128 q, rat_t *out) {
  /* q is an exponent between 2 and 64, so it belongs in a plain integer: the
   * loop counters below are bounded by it, and keeping them 128-bit made the
   * code need comparisons that only exist for the rational type. */
  int64_t qi = 0;
  if (cst_i128_is_neg(base.n) || cst_i128_cmp(base.d, cst_i128_from_int(0)) <= 0 ||
      cst_i128_cmp(q, cst_i128_from_int(2)) < 0 ||
      cst_i128_cmp(q, cst_i128_from_int(64)) > 0)
    return 0;
  if (cst_i128_fits_i64(q, &qi) != 0)
    return 0;
  i128 rn = cst_i128_from_int(0), rd = cst_i128_from_int(0);
  if (i128_nth_root(base.n, (int)qi, &rn) != 0 ||
      i128_nth_root(base.d, (int)qi, &rd) != 0)
    return 0;
  /* i128_nth_root floors, so it is exact only if the root reproduces the
   * base. Checking this is the whole difference between 27^(1/3) = 3 and
   * 26^(1/3) silently becoming 2. */
  i128 chk = cst_i128_from_int(1);
  for (int64_t i = 0; i < qi; i++)
    if (i128_mul(chk, rn, &chk) != 0)
      return 0;
  if (!cst_i128_eq(chk, base.n))
    return 0;
  chk = cst_i128_from_int(1);
  for (int64_t i = 0; i < qi; i++)
    if (i128_mul(chk, rd, &chk) != 0)
      return 0;
  if (!cst_i128_eq(chk, base.d))
    return 0;
  rat_norm(out, rn, rd);
  return 1;
}

/* base^(p/q) as an exact rational, when it is one. p >= 1, q >= 2. */
static int rat_exact_pow(rat_t base, rat_t e, rat_t *out) {
  /* p and q are small counting numbers; see rat_exact_root. */
  int64_t p = 0;
  if (cst_i128_cmp(e.n, cst_i128_from_int(1)) < 0 ||
      cst_i128_cmp(e.n, cst_i128_from_int(64)) > 0 ||
      cst_i128_cmp(e.d, cst_i128_from_int(2)) < 0 ||
      cst_i128_cmp(e.d, cst_i128_from_int(64)) > 0)
    return 0;
  if (cst_i128_fits_i64(e.n, &p) != 0)
    return 0;
  rat_t root;
  if (!rat_exact_root(base, e.d, &root))
    return 0;
  rat_t val = rat_make(cst_i128_from_int(1), cst_i128_from_int(1));
  for (int64_t i = 0; i < p; i++)
    if (rat_mul(val, root, &val) != 0)
      return 0;
  *out = val;
  return 1;
}

static void rat_norm(rat_t *r, i128 n, i128 d) {
  if (cst_i128_is_zero(d) || cst_i128_is_zero(n)) {
    r->n = cst_i128_from_int(0);
    r->d = cst_i128_from_int(1);
    return;
  }
  if (cst_i128_is_neg(d)) {
    n = cst_i128_neg(n);
    d = cst_i128_neg(d);
  }
  /* g divides both by construction and is non-zero (n and d are non-zero
   * here), so the unchecked division form is exact. */
  i128 g = i128_gcd(n, d);
  r->n = cst_i128_div(n, g);
  r->d = cst_i128_div(d, g);
}

static rat_t rat_make(i128 n, i128 d) {
  rat_t r;
  r.n = n;
  r.d = d;
  return r;
}

static rat_t rat_i(i128 v) {
  /* Field by field, not `{v, one}`: i128 is a struct on targets without
   * __int128 (i686, and anything else 32-bit), so a brace list that works
   * for a native scalar trips -Wmissing-braces there. */
  rat_t r;
  r.n = v;
  r.d = cst_i128_from_int(1);
  return r;
}

static int rat_add(rat_t a, rat_t b, rat_t *out) {
  i128 t1, t2, s, d;
  if (i128_mul(a.n, b.d, &t1) || i128_mul(b.n, a.d, &t2) ||
      i128_add(t1, t2, &s) || i128_mul(a.d, b.d, &d))
    return -1;
  rat_norm(out, s, d);
  return 0;
}

static int rat_sub(rat_t a, rat_t b, rat_t *out) {
  rat_t nb = rat_make(cst_i128_neg(b.n), b.d);
  return rat_add(a, nb, out);
}

static int rat_mul(rat_t a, rat_t b, rat_t *out) {
  i128 n, d;
  if (i128_mul(a.n, b.n, &n) || i128_mul(a.d, b.d, &d))
    return -1;
  rat_norm(out, n, d);
  return 0;
}

static int rat_div(rat_t a, rat_t b, rat_t *out) {
  if (cst_i128_is_zero(b.n))
    return -1;
  i128 n, d;
  if (i128_mul(a.n, b.d, &n) || i128_mul(a.d, b.n, &d))
    return -1;
  rat_norm(out, n, d);
  return 0;
}

static int rat_neg(rat_t a) { return cst_i128_is_neg(a.n); }
static int rat_zero(rat_t a) { return cst_i128_is_zero(a.n); }
static int rat_one(rat_t a) {
  return cst_i128_eq(a.n, cst_i128_from_int(1)) &&
         cst_i128_eq(a.d, cst_i128_from_int(1));
}
static int rat_integer(rat_t a) { return cst_i128_eq(a.d, cst_i128_from_int(1)); }

static void i128_text(i128 v, char *out, size_t sz) {
  char tmp[64];
  int i = 0, neg = cst_i128_is_neg(v);
  i128 u = cst_i128_abs(v);
  if (cst_i128_is_zero(u))
    tmp[i++] = '0';
  /* Decimal extraction on the unsigned magnitude, through divmod so the digit
   * comes back as the remainder rather than by subtracting a product. */
  while (!cst_i128_is_zero(u)) {
    i128 q, rem;
    int64_t digit = 0;
    if (cst_i128_divmod(u, cst_i128_from_int(10), &q, &rem) != 0)
      break;
    /* rem is the remainder modulo 10 of a non-negative value: 0..9. */
    cst_i128_fits_i64(rem, &digit);
    tmp[i++] = (char)('0' + (int)digit);
    u = q;
  }
  size_t j = 0;
  if (neg && j + 1 < sz)
    out[j++] = '-';
  while (i > 0 && j + 1 < sz)
    out[j++] = tmp[--i];
  out[j] = 0;
}

/* Exact rational as text: "n" or "n/d". Truncation is impossible in
 * practice (128-bit values fit in 40 digits) and harmless if it happened. */
static void rat_text(rat_t a, char *out, size_t sz) {
  char nb[48], db[48];
  i128_text(a.n, nb, sizeof nb);
  if (cst_i128_eq(a.d, cst_i128_from_i64(1))) {
    snprintf(out, sz, "%s", nb);
    return;
  }
  i128_text(a.d, db, sizeof db);
  char tmp[100];
  snprintf(tmp, sizeof tmp, "%s/%s", nb, db);
  memcpy(out, tmp, sz - 1 < strlen(tmp) ? sz - 1 : strlen(tmp));
  out[sz - 1 < strlen(tmp) ? sz - 1 : strlen(tmp)] = 0;
}

static long double rat_ld(rat_t a) {
  return cst_i128_to_ld(a.n) / cst_i128_to_ld(a.d);
}

/* ---------- nodes ---------- */

/* N_MOD is `a mod b`: the one operator a derivation reaches for constantly
 * and a plain expression printer has no symbol for. It is a node of its own
 * rather than sugar for a - b*floor(a/b), so the exact integer case folds in
 * the canonical form (2^100 mod 1000 = 376, exactly, not approximately). */
enum { N_NUM, N_VAR, N_ADD, N_MUL, N_NEG, N_POW, N_DIV, N_MOD, N_FUNC };

enum {
  F_SIN,
  F_COS,
  F_TAN,
  F_ASIN,
  F_ACOS,
  F_ATAN,
  F_SQRT,
  F_EXP,
  F_LN,
  F_ABS,
  F_PI,
  F_E,
  F_COUNT
};

static const char *const FN_NAME[F_COUNT] = {"sin", "cos",  "tan", "asin",
                                             "acos", "atan", "sqrt", "exp",
                                             "ln",  "abs"};

typedef struct node node;
struct node {
  int kind;
  int fn;    /* N_FUNC */
  int var;   /* N_VAR: variable index */
  int exp;   /* N_POW: integer exponent, -1 when symbolic */
  rat_t num; /* N_NUM */
  node *a, *b;
  char *key; /* atoms only: canonical text of this base, used for merging */
};

typedef struct atom {
  node *base;
  /* A rational exponent, not an int: sqrt(x) is x^(1/2) and x^(-3/2) is one
   * atom, otherwise the two spellings of the same radical never meet and a
   * quotient of them cannot cancel. */
  rat_t exp;
  struct atom *next;
  const char *key;
  /* The variable's name, for N_VAR bases only. Ordering by index tied the
   * canonical text to the order the variables happened to be written in. */
  const char *vname;
} atom;

typedef struct term {
  rat_t coef;
  atom *mono; /* NULL = constant term */
  struct term *next;
} term;

typedef struct {
  term *head, *tail;
  int n;
} poly;

struct cst_math {
  char err[256];
  /* Conditions the last answer silently dropped, if any. Cancelling (x^2-1)/
   * (x-1) to x+1 is true except where the cancelled factor is zero, and a
   * derivation that loses that hole never gets it back: the caller appends
   * this to whatever it prints. Empty means "no restriction found". */
  char cond[192];
  char vars[MAX_VARS][MAX_NAME];
  int nvars;
  void **arena;
  size_t narena, carena;
};

/* ---------- arena ---------- */

static void *m_get(cst_math_t *m, size_t n) {
  void *p = calloc(1, n);
  if (!p)
    return NULL;
  if (m->narena == m->carena) {
    size_t nc = m->carena ? m->carena * 2 : 64;
    void **np = (void **)realloc(m->arena, nc * sizeof *np);
    if (!np) {
      free(p);
      return NULL;
    }
    m->arena = np;
    m->carena = nc;
  }
  m->arena[m->narena++] = p;
  return p;
}

static char *m_text(cst_math_t *m, const char *s) {
  size_t n = strlen(s) + 1;
  char *p = (char *)m_get(m, n);
  if (p)
    memcpy(p, s, n);
  return p;
}

static node *node_new(cst_math_t *m, int kind) {
  node *n = (node *)m_get(m, sizeof *n);
  if (n)
    n->kind = kind;
  return n;
}

static node *num_node(cst_math_t *m, rat_t v) {
  node *n = node_new(m, N_NUM);
  if (n)
    n->num = v;
  return n;
}

static node *int_node(cst_math_t *m, i128 v) {
  return num_node(m, rat_i(v));
}

static node *var_node(cst_math_t *m, int var) {
  node *n = node_new(m, N_VAR);
  if (n)
    n->var = var;
  return n;
}

static node *bin_node(cst_math_t *m, int kind, node *a, node *b) {
  node *n = node_new(m, kind);
  if (!n)
    return NULL;
  n->a = a;
  n->b = b;
  return n;
}

static node *un_node(cst_math_t *m, int kind, node *a) {
  node *n = node_new(m, kind);
  if (!n)
    return NULL;
  n->a = a;
  return n;
}

static node *pow_node(cst_math_t *m, node *base, int e) {
  node *n = node_new(m, N_POW);
  if (!n)
    return NULL;
  n->a = base;
  n->exp = e;
  n->b = int_node(m, cst_i128_from_int(e));
  return n;
}

static node *func_node(cst_math_t *m, int fn, node *arg) {
  node *n = node_new(m, N_FUNC);
  if (!n)
    return NULL;
  n->fn = fn;
  n->a = arg;
  return n;
}

/* ---------- printing ---------- */

static int node_prec(const node *n) {
  switch (n->kind) {
  case N_ADD:
    return 1;
  case N_MUL:
  case N_DIV:
  case N_MOD:
    return 2;
  case N_NEG:
    return 3;
  case N_POW:
    return 4;
  default:
    return 5;
  }
}

static void print_node(cst_math_t *m, node *n, int parent, cst_buf_t *b);

static void print_node(cst_math_t *m, node *n, int parent, cst_buf_t *b) {
  char tmp[80];
  if (!n) {
    cst_buf_puts(b, "?");
    return;
  }
  int par = node_prec(n) < parent;
  switch (n->kind) {
  case N_NUM:
    rat_text(n->num, tmp, sizeof tmp);
    cst_buf_puts(b, tmp);
    return;
  case N_VAR:
    cst_buf_puts(b, n->var >= 0 && n->var < m->nvars ? m->vars[n->var] : "?");
    return;
  case N_FUNC:
    if (n->fn == F_PI || n->fn == F_E) {
      cst_buf_puts(b, n->fn == F_PI ? "pi" : "e");
      return;
    }
    cst_buf_printf(b, "%s(", FN_NAME[n->fn]);
    print_node(m, n->a, 0, b);
    cst_buf_puts(b, ")");
    return;
  case N_NEG:
    if (par)
      cst_buf_puts(b, "(");
    cst_buf_puts(b, "-");
    /* "-a*b" and "-a/b" are unambiguous; only a sum needs the parentheses */
    print_node(m, n->a, node_prec(n) - 1, b);
    if (par)
      cst_buf_puts(b, ")");
    return;
  case N_POW:
    if (par)
      cst_buf_puts(b, "(");
    /* A rational number as a power base needs parentheses. `27/8^(1/3)` reads
     * back as 27/(8^(1/3)) = 27/2, so printing (27/8)^(1/3) without them made
     * the kernel's own output parse into a different expression — the one bug
     * a text printer must never have, since every downstream check (round
     * trip, equivalence, a reader copying the answer) trusts that text. */
    if (n->a && n->a->kind == N_NUM && !cst_i128_eq(n->a->num.d, cst_i128_from_i64(1))) {
      cst_buf_puts(b, "(");
      print_node(m, n->a, 0, b);
      cst_buf_puts(b, ")");
    } else if (n->a && n->a->kind == N_POW) {
      /* `^` is right associative, so a power base must be bracketed too:
       * (x^(1/3))^3 printed without them reads back as x^((1/3)^3) =
       * x^(1/27). That is not a cosmetic slip — the kernel's own answer,
       * copied back in, evaluates to 1.08 instead of 8 for x = 8. */
      cst_buf_puts(b, "(");
      print_node(m, n->a, 0, b);
      cst_buf_puts(b, ")");
    } else
      print_node(m, n->a, node_prec(n), b);
    cst_buf_puts(b, "^");
    if (n->exp >= 0)
      cst_buf_printf(b, "%d", n->exp);
    else {
      cst_buf_puts(b, "(");
      print_node(m, n->b, 0, b);
      cst_buf_puts(b, ")");
    }
    if (par)
      cst_buf_puts(b, ")");
    return;
  case N_ADD:
    if (par)
      cst_buf_puts(b, "(");
    print_node(m, n->a, node_prec(n), b);
    if (n->b && n->b->kind == N_NEG) {
      cst_buf_puts(b, " - ");
      print_node(m, n->b->a, node_prec(n), b);
    } else {
      cst_buf_puts(b, " + ");
      print_node(m, n->b, node_prec(n), b);
    }
    if (par)
      cst_buf_puts(b, ")");
    return;
  case N_MUL:
    if (par)
      cst_buf_puts(b, "(");
    print_node(m, n->a, node_prec(n), b);
    cst_buf_puts(b, "*");
    print_node(m, n->b, node_prec(n), b);
    if (par)
      cst_buf_puts(b, ")");
    return;
  case N_DIV:
    if (par)
      cst_buf_puts(b, "(");
    print_node(m, n->a, node_prec(n), b);
    cst_buf_puts(b, "/");
    print_node(m, n->b, node_prec(n) + 1, b);
    if (par)
      cst_buf_puts(b, ")");
    return;
  case N_MOD:
    if (par)
      cst_buf_puts(b, "(");
    print_node(m, n->a, node_prec(n), b);
    cst_buf_puts(b, " mod ");
    print_node(m, n->b, node_prec(n) + 1, b);
    if (par)
      cst_buf_puts(b, ")");
    return;
  }
  cst_buf_puts(b, "?");
}

/* ---------- LaTeX printing ----------
 *
 * A second printer over the same tree: the presentation layer needs
 * typesetting, and the text printer must not grow notation it cannot be
 * parsed back from. Both walk the same nodes, so there is one source of
 * truth for "what the formula is"; only "how it is written" differs.
 *
 * Everything emitted here is a KaTeX-supported construct: \frac, \sqrt,
 * \left...\right, ^{}, \cdot, the standard \sin/\arcsin/\ln names, and
 * \mathrm for a multi-character variable name.
 */

static void rat_latex(rat_t a, cst_buf_t *b) {
  char nb[48], db[48];
  i128_text(a.n, nb, sizeof nb);
  if (cst_i128_eq(a.d, cst_i128_from_i64(1))) {
    cst_buf_puts(b, nb);
    return;
  }
  if ((cst_i128_cmp(a.n, cst_i128_from_i64(0)) < 0)) {
    i128_text(cst_i128_neg(a.n), nb, sizeof nb);
    cst_buf_puts(b, "-");
  }
  i128_text(a.d, db, sizeof db);
  cst_buf_printf(b, "\\frac{%s}{%s}", nb, db);
}

static void put_var_latex(const char *name, cst_buf_t *b) {
  if (name[0] && !name[1])
    cst_buf_puts(b, name);
  else
    cst_buf_printf(b, "\\mathrm{%s}", name);
}

/* The named functions, in FN_NAME order. The F_SQRT and F_ABS slots are
 * never read: those two are not written as name(argument) in LaTeX and are
 * built by hand below. */
static const char *FN_LATEX[F_COUNT] = {"\\sin", "\\cos",  "\\tan",
                                        "\\arcsin", "\\arccos", "\\arctan",
                                        "",     "\\exp",  "\\ln",
                                        ""};

static void print_node_latex(cst_math_t *m, node *n, int parent, cst_buf_t *b) {
  if (!n) {
    cst_buf_puts(b, "?");
    return;
  }
  int par = node_prec(n) < parent;
  switch (n->kind) {
  case N_NUM:
    if (par)
      cst_buf_puts(b, "\\left(");
    rat_latex(n->num, b);
    if (par)
      cst_buf_puts(b, "\\right)");
    return;
  case N_VAR:
    put_var_latex(n->var >= 0 && n->var < m->nvars ? m->vars[n->var] : "?",
                  b);
    return;
  case N_FUNC:
    if (n->fn == F_PI) {
      cst_buf_puts(b, "\\pi");
      return;
    }
    if (n->fn == F_E) {
      cst_buf_puts(b, "e");
      return;
    }
    if (n->fn == F_SQRT) {
      cst_buf_puts(b, "\\sqrt{");
      print_node_latex(m, n->a, 0, b);
      cst_buf_puts(b, "}");
      return;
    }
    if (n->fn == F_ABS) {
      cst_buf_puts(b, "\\left|");
      print_node_latex(m, n->a, 0, b);
      cst_buf_puts(b, "\\right|");
      return;
    }
    if (n->fn == F_EXP) { /* e^{...}: \exp(x) is the same thing, this reads */
      cst_buf_puts(b, "e^{");
      print_node_latex(m, n->a, 0, b);
      cst_buf_puts(b, "}");
      return;
    }
    if (!*FN_LATEX[n->fn]) { /* F_SQRT / F_ABS land here only by mistake */
      cst_buf_puts(b, "\\operatorname{?}");
      return;
    }
    cst_buf_puts(b, FN_LATEX[n->fn]);
    cst_buf_puts(b, "\\left(");
    print_node_latex(m, n->a, 0, b);
    cst_buf_puts(b, "\\right)");
    return;
  case N_NEG:
    if (par)
      cst_buf_puts(b, "\\left(");
    cst_buf_puts(b, "-");
    print_node_latex(m, n->a, node_prec(n) - 1, b);
    if (par)
      cst_buf_puts(b, "\\right)");
    return;
  case N_POW:
    if (par)
      cst_buf_puts(b, "\\left(");
    /* a fraction or a power base needs braces, not parentheses */
    if (n->a && n->a->kind == N_NUM && !cst_i128_eq(n->a->num.d, cst_i128_from_i64(1))) {
      /* same reason as the text printer: \frac{27}{8}^{\frac{1}{3}} is
       * ambiguous to a reader even when KaTeX binds it the way we mean */
      cst_buf_puts(b, "\\left(");
      print_node_latex(m, n->a, 0, b);
      cst_buf_puts(b, "\\right)");
    } else if (n->a && (n->a->kind == N_ADD || n->a->kind == N_NEG))
      print_node_latex(m, n->a, node_prec(n) + 1, b);
    else if (n->a && n->a->kind == N_DIV) {
      cst_buf_puts(b, "\\left(");
      print_node_latex(m, n->a, 0, b);
      cst_buf_puts(b, "\\right)");
    } else if (n->a && n->a->kind == N_POW) {
      /* Same reason as the text printer: a superscript on a superscript does
       * not typeset the way the tree means. */
      cst_buf_puts(b, "\\left(");
      print_node_latex(m, n->a, 0, b);
      cst_buf_puts(b, "\\right)");
    } else
      print_node_latex(m, n->a, node_prec(n), b);
    cst_buf_puts(b, "^{");
    if (n->exp >= 0)
      cst_buf_printf(b, "%d", n->exp);
    else
      print_node_latex(m, n->b, 0, b);
    cst_buf_puts(b, "}");
    if (par)
      cst_buf_puts(b, "\\right)");
    return;
  case N_ADD:
    if (par)
      cst_buf_puts(b, "\\left(");
    print_node_latex(m, n->a, node_prec(n), b);
    if (n->b && n->b->kind == N_NEG) {
      cst_buf_puts(b, " - ");
      print_node_latex(m, n->b->a, node_prec(n), b);
    } else {
      cst_buf_puts(b, " + ");
      print_node_latex(m, n->b, node_prec(n), b);
    }
    if (par)
      cst_buf_puts(b, "\\right)");
    return;
  case N_MUL:
    if (par)
      cst_buf_puts(b, "\\left(");
    print_node_latex(m, n->a, node_prec(n), b);
    /* "2x" is the way a person writes it; anything else keeps the dot */
    if (!(n->a && n->a->kind == N_NUM))
      cst_buf_puts(b, " \\cdot ");
    print_node_latex(m, n->b, node_prec(n), b);
    if (par)
      cst_buf_puts(b, "\\right)");
    return;
  case N_DIV:
    if (par)
      cst_buf_puts(b, "\\left(");
    cst_buf_puts(b, "\\frac{");
    print_node_latex(m, n->a, 0, b);
    cst_buf_puts(b, "}{");
    print_node_latex(m, n->b, 0, b);
    cst_buf_puts(b, "}");
    if (par)
      cst_buf_puts(b, "\\right)");
    return;
  case N_MOD:
    if (par)
      cst_buf_puts(b, "\\left(");
    print_node_latex(m, n->a, node_prec(n), b);
    cst_buf_puts(b, "\\bmod ");
    print_node_latex(m, n->b, node_prec(n), b);
    if (par)
      cst_buf_puts(b, "\\right)");
    return;
  }
  cst_buf_puts(b, "?");
}

/* Canonical text of a node, cached on the node. The cache lives in the same
 * arena as the node: the arena is released as a block, so a malloc'd key
 * would outlive it. */
static const char *node_key(cst_math_t *m, node *n) {
  if (n->key)
    return n->key;
  cst_buf_t b = {0};
  print_node(m, n, 0, &b);
  n->key = b.buf ? m_text(m, b.buf) : m_text(m, "?");
  cst_buf_free(&b);
  return n->key;
}

/* ---------- parser ---------- */

typedef struct {
  const char *s;
  size_t i;
  cst_math_t *m;
  int err;
} lex_t;

static int var_index(cst_math_t *m, const char *name, size_t len) {
  for (int i = 0; i < m->nvars; i++) {
    if (strlen(m->vars[i]) == len && strncmp(m->vars[i], name, len) == 0)
      return i;
  }
  if (m->nvars >= MAX_VARS || len == 0 || len >= MAX_NAME)
    return -1;
  memcpy(m->vars[m->nvars], name, len);
  m->vars[m->nvars][len] = 0;
  return m->nvars++;
}

static void skip_ws(lex_t *L) {
  while (L->s[L->i] == ' ' || L->s[L->i] == '\t' || L->s[L->i] == '\n' ||
         L->s[L->i] == '\r')
    L->i++;
}

static int peek(lex_t *L) {
  skip_ws(L);
  return (unsigned char)L->s[L->i];
}

static void fail(lex_t *L, const char *msg) {
  if (!L->err) {
    snprintf(L->m->err, sizeof L->m->err, "%s (at offset %zu)", msg, L->i);
    L->err = 1;
  }
}

static node *parse_expr(lex_t *L, int depth);
static node *parse_power(lex_t *L, int depth);
static int starts_primary(lex_t *L);
static node *parse_abs_arg(lex_t *L, int depth);
static node *parse_bare_arg(lex_t *L, int depth);

static int word_at(const char *p, const char *w) {
  size_t n = strlen(w);
  if (strncmp(p, w, n) != 0)
    return 0;
  return !(isalnum((unsigned char)p[n]) || p[n] == '_');
}

static node *parse_number(lex_t *L) {
  char digits[80];
  size_t nd = 0, frac = 0;
  int dot = 0;
  const char *p = L->s + L->i;
  while (isdigit((unsigned char)*p) || (*p == '.' && !dot)) {
    if (*p == '.')
      dot = 1;
    else {
      if (nd + 1 >= sizeof digits) {
        fail(L, "number literal too long");
        return NULL;
      }
      digits[nd++] = *p;
      if (dot)
        frac++;
    }
    p++;
  }
  if (nd == 0) {
    fail(L, "expected a number");
    return NULL;
  }
  /* exponent form: fold into the mantissa when it stays exact (x*10^0). */
  int e10 = 0;
  if ((*p == 'e' || *p == 'E') &&
      (isdigit((unsigned char)p[1]) ||
       ((p[1] == '-' || p[1] == '+') && isdigit((unsigned char)p[2])))) {
    const char *q = p + 1;
    int sign = 1;
    if (*q == '-' || *q == '+') {
      if (*q == '-')
        sign = -1;
      q++;
    }
    int v = 0;
    while (isdigit((unsigned char)*q) && v < 400) {
      v = v * 10 + (*q - '0');
      q++;
    }
    e10 = sign * v;
    p = q;
  }
  digits[nd] = 0;
  L->i = (size_t)(p - L->s);
  i128 mant = cst_i128_from_i64(0);
  for (size_t k = 0; k < nd; k++) {
    int dg = digits[k] - '0';
    if (i128_mul(mant, cst_i128_from_i64(10), &mant) || i128_add(mant, cst_i128_from_int(dg), &mant)) {
      fail(L, "number literal too large for exact arithmetic");
      return NULL;
    }
  }
  i128 den = cst_i128_from_i64(1), num = mant;
  int scale = e10 - (int)frac;
  for (int k = 0; k < (scale < 0 ? -scale : scale); k++) {
    i128 t;
    if (scale < 0) {
      if (i128_mul(den, cst_i128_from_i64(10), &den)) {
        fail(L, "number literal too large for exact arithmetic");
        return NULL;
      }
    } else {
      if (i128_mul(num, cst_i128_from_i64(10), &t)) {
        fail(L, "number literal too large for exact arithmetic");
        return NULL;
      }
      num = t;
    }
  }
  rat_t r;
  rat_norm(&r, num, den);
  return num_node(L->m, r);
}

static node *parse_primary(lex_t *L, int depth) {
  if (depth > MAX_DEPTH) {
    fail(L, "expression nested too deeply");
    return NULL;
  }
  int c = peek(L);
  /* |x| is abs(x). A vertical bar has no other arithmetic meaning here, so
   * reading it as an absolute value costs nothing and saves the user from
   * remembering the function name. Nested bars ("||x||") would be ambiguous
   * and are not attempted: they fall through to the argument parser and are
   * refused there. */
  if (c == '|') {
    L->i++;
    node *arg = parse_abs_arg(L, depth + 1);
    if (!arg)
      return NULL;
    if (peek(L) != '|') {
      fail(L, "expected a closing '|' for an absolute value");
      return NULL;
    }
    L->i++;
    return func_node(L->m, F_ABS, arg);
  }
  if (c == '(') {
    L->i++;
    node *n = parse_expr(L, depth + 1);
    if (!n)
      return NULL;
    if (peek(L) != ')') {
      fail(L, "expected ')'");
      return NULL;
    }
    L->i++;
    return n;
  }
  if (c == '-') {
    L->i++;
    /* unary minus binds looser than '^': -x^2 is -(x^2), not (-x)^2 */
    node *n = parse_power(L, depth + 1);
    return n ? un_node(L->m, N_NEG, n) : NULL;
  }
  if (c == '+') {
    L->i++;
    return parse_power(L, depth + 1);
  }
  if (isdigit(c) || c == '.')
    return parse_number(L);

  if (isalpha(c) || c == '_') {
    const char *p = L->s + L->i;
    if (word_at(p, "pi")) {
      L->i += 2;
      return func_node(L->m, F_PI, NULL);
    }
    char name[MAX_NAME];
    size_t k = 0;
    while ((isalnum((unsigned char)*p) || *p == '_') && k + 1 < sizeof name)
      name[k++] = *p++;
    name[k] = 0;
    if (strcmp(name, "e") == 0) {
      L->i += 1;
      return func_node(L->m, F_E, NULL);
    }
    if (strcmp(name, "min") == 0 || strcmp(name, "max") == 0) {
      L->i += k;
      if (peek(L) != '(') {
        fail(L, "min and max take two arguments, as min(a,b)");
        return NULL;
      }
      L->i++;
      node *x = parse_expr(L, depth + 1);
      if (!x)
        return NULL;
      if (peek(L) != ',') {
        fail(L, "expected a ',' between the two arguments of min/max");
        return NULL;
      }
      L->i++;
      node *y = parse_expr(L, depth + 1);
      if (!y)
        return NULL;
      if (peek(L) != ')') {
        fail(L, "expected ')' closing min/max");
        return NULL;
      }
      L->i++;
      /* min(a,b) and max(a,b) are written here with |.| rather than given a
       * node of their own:
       *
       *     min(a,b) = (a + b - |a - b|)/2
       *     max(a,b) = (a + b + |a - b|)/2
       *
       * The two identities are exact for every real a and b, so nothing is
       * approximated, and every operator the kernel already has — canonical
       * form, sign normalisation of |.|, differentiation, evaluation,
       * equivalence, LaTeX — applies without a second implementation that
       * could disagree with the first. A binary function node would have
       * needed its own printer, evaluator, derivative and canonical-form
       * case, and a second copy of the same mathematics is a second place to
       * be wrong. */
      cst_math_t *m = L->m;
      node *diff = bin_node(m, N_ADD, x, un_node(m, N_NEG, y));
      node *ad = diff ? func_node(m, F_ABS, diff) : NULL;
      node *sum = bin_node(m, N_ADD, x, y);
      node *num = NULL;
      if (sum && ad) {
        num = strcmp(name, "min") == 0 ? bin_node(m, N_ADD, sum, un_node(m, N_NEG, ad))
                                       : bin_node(m, N_ADD, sum, ad);
      }
      node *two = int_node(m, cst_i128_from_i64(2));
      if (!num || !two)
        return NULL;
      return bin_node(m, N_DIV, num, two);
    }
    int fn = -1;
    for (int i = 0; i < F_PI; i++) { /* FN_NAME only names real functions */
      if (strcmp(name, FN_NAME[i]) == 0) {
        fn = i;
        break;
      }
    }
    /* log/lg are what people type for the natural logarithm. Without this
     * they fell through to the variable path and `log(x)` parsed as log*x —
     * a settled-looking wrong answer, the failure this kernel exists to
     * avoid. Other bases are not aliased: `log10` must not silently become
     * ln, so anything else named log* is refused below by parens. */
    if (fn < 0 && (strcmp(name, "log") == 0 || strcmp(name, "lg") == 0))
      fn = F_LN;
    if (fn >= 0) {
      L->i += k;
      /* sin^2(x): the conventional reading is (sin x)^2, so take the
       * exponent first and apply it to the whole call. */
      int outer_exp = -1;
      if (peek(L) == '^') {
        size_t save = L->i;
        L->i++;
        node *ex = parse_power(L, depth + 1);
        if (!ex) {
          L->i = save;
          return NULL;
        }
        /* The exponent must be a whole number small enough for an int. The
         * value lives in an i128, which is a struct on a 32-bit target, so
         * the range test goes through cst_i128_fits_i64 rather than
         * comparing it to a literal. */
        int64_t ev = 0;
        int whole = 0;
        if (ex->kind == N_NUM && rat_integer(ex->num) &&
            cst_i128_fits_i64(ex->num.n, &ev) == 0) {
          whole = ev >= 0 && ev <= MAX_INT_EXP;
        } else if (ex->kind == N_NEG && ex->a && ex->a->kind == N_NUM &&
                   rat_integer(ex->a->num) &&
                   cst_i128_fits_i64(ex->a->num.n, &ev) == 0) {
          whole = ev >= 0 && ev <= MAX_INT_EXP;
          ev = -ev;
        }
        if (!whole) {
          fail(L, "the exponent on a function name must be a whole number "
                  "(sin^2(x), not sin^x(x))");
          return NULL;
        }
        outer_exp = (int)ev;
      }
      if (peek(L) == '(') {
        L->i++;
        node *arg = parse_expr(L, depth + 1);
        if (!arg)
          return NULL;
        if (peek(L) != ')') {
          fail(L, "expected ')' closing a function argument");
          return NULL;
        }
        L->i++;
        node *call = func_node(L->m, fn, arg);
        if (!call)
          return NULL;
        return outer_exp >= 0 ? pow_node(L->m, call, outer_exp) : call;
      }
      /* sin x — no parentheses. See parse_bare_arg: the argument runs over the
       * adjacent factors, so `sin 2x` is sin(2x) and `sin x^2` is sin(x^2). */
      if (!isdigit(peek(L)) && peek(L) != '.' && peek(L) != '(' &&
          !isalpha(peek(L)) && peek(L) != '_') {
        fail(L, "expected '(' or an argument after a function name");
        return NULL;
      }
      node *arg = parse_bare_arg(L, depth);
      if (!arg)
        return NULL;
      node *call = func_node(L->m, fn, arg);
      if (!call)
        return NULL;
      if (outer_exp >= 0)
        return pow_node(L->m, call, outer_exp);
      return call;
    }
    int idx = var_index(L->m, name, k);
    if (idx < 0) {
      fail(L, "too many variables (max 16, names under 32 bytes)");
      return NULL;
    }
    /* `log10(x)`, `sinh(x)`, `foo(x)`: a *compound* name followed by '(' is a
     * function call, and this kernel does not know it. Reading it as a product
     * (log10 * x) is a settled-looking wrong answer, so refuse instead.
     *
     * A single letter is not that case: in algebraic notation `x(x+1)` and
     * `2x(x+1)` are products, and they are how people write a factored
     * polynomial every day. Refusing them was friction with no protection
     * bought — `log10` and `sinh` are compound names, which is exactly the
     * shape this check is left to catch. */
    {
      size_t at = L->i + k;
      while (L->s[at] == ' ' || L->s[at] == '\t')
        at++;
      if (k > 1 && L->s[at] == '(') {
        snprintf(L->m->err, sizeof L->m->err,
                 "'%.*s(' is not a function this kernel knows. Available: "
                 "sin cos tan asin acos atan sqrt exp ln log lg abs min max "
                 "(and `log` is ln). For a product write %.*s*(...).",
                 (int)(k > 24 ? 24 : k), name, (int)(k > 24 ? 24 : k), name);
        L->err = 1;
        return NULL;
      }
    }
    L->i += k;
    return var_node(L->m, idx);
  }
  fail(L, c ? "unexpected character" : "unexpected end of the expression");
  return NULL;
}

static node *parse_power(lex_t *L, int depth) {
  node *base = parse_primary(L, depth);
  if (!base)
    return NULL;
  if (peek(L) != '^')
    return base;
  L->i++;
  node *ex = parse_power(L, depth + 1); /* right associative */
  if (!ex)
    return NULL;
  /* The exponent arrives as a tree: "-2" is N_NEG(2), not the number -2,
   * because a leading minus binds looser than '^'. Read the integer out of
   * either shape, or the negative-exponent handling below never fires. */
  int ex_neg = 0;
  node *ex_num = ex;
  if (ex->kind == N_NEG && ex->a) {
    ex_neg = 1;
    ex_num = ex->a;
  }
  /* "1/2" in an exponent is a division node and "-1/2" a division whose
   * numerator is N_NEG(1) — the parser has no constant folding, and the minus
   * binds to the numerator, not to the quotient. Fold the literal cases here so
   * `x^(1/2)` and `sqrt(x)` end up as one tree instead of two spellings the
   * equivalence check then has to report as undecided. */
  if (ex_num->kind == N_DIV && ex_num->a && ex_num->b) {
    node *nnum = ex_num->a, *nden = ex_num->b;
    int inner_neg = 0;
    if (nnum->kind == N_NEG && nnum->a) {
      inner_neg = 1;
      nnum = nnum->a;
    }
    if (nnum->kind == N_NUM && nden->kind == N_NUM &&
        !rat_zero(nden->num)) {
      rat_t q;
      if (rat_div(nnum->num, nden->num, &q) == 0) {
        if (inner_neg)
          q.n = cst_i128_neg(q.n);
        ex_num = num_node(L->m, q);
      }
    }
  }
  /* Integer exponents, negative included: x^(-2) is 1/x^2, and treating it as
   * an opaque atom made `1/x` and `x^(-1)` two different expressions that
   * sample identically — an equivalence the kernel could not decide and
   * therefore mis-reported. A negative power is rewritten as a reciprocal so
   * there is exactly one internal spelling for a negative exponent. */
  if (ex_num->kind == N_NUM && rat_integer(ex_num->num) &&
      (cst_i128_cmp(ex_num->num.n, cst_i128_from_i64(MAX_INT_EXP)) <= 0 &&
       cst_i128_cmp(ex_num->num.n, cst_i128_from_i64(-MAX_INT_EXP)) >= 0)) {
    int e = cst_i128_to_int(ex_num->num.n);
    if (ex_neg)
      e = -e;
    if (e >= 0)
      return pow_node(L->m, base, e);
    node *one = int_node(L->m, cst_i128_from_i64(1));
    node *pos = pow_node(L->m, base, -e);
    return (one && pos) ? bin_node(L->m, N_DIV, one, pos) : NULL;
  }
  /* A square root has two spellings in ordinary notation — sqrt(x) and
   * x^(1/2) — and the parser used to keep them as different atoms, so
   * `equiv sqrt(x) x^(1/2)` reported NOT IDENTICAL for one function. Fold the
   * half-power onto F_SQRT: that is the spelling the printer emits and the one
   * the derivative and evaluator already understand. x^(-1/2) becomes
   * 1/sqrt(x) for the same reason. */
  if (ex_num->kind == N_NUM) {
    /* Read the sign off the folded rational, not off where the minus happened
     * to sit in the source: "x^(-1/2)" and "x^(-(1/2))" are the same thing. */
    rat_t v = ex_num->num;
    if (ex_neg)
      v.n = cst_i128_neg(v.n);
    int is_half = cst_i128_eq(v.n, cst_i128_from_i64(1)) && cst_i128_eq(v.d, cst_i128_from_i64(2));
    int is_neg_half = cst_i128_eq(v.n, cst_i128_from_i64(-1)) && cst_i128_eq(v.d, cst_i128_from_i64(2));
    if (is_half || is_neg_half) {
      node *root = func_node(L->m, F_SQRT, base);
      if (!root)
        return NULL;
      if (is_half)
        return root;
      node *one = int_node(L->m, cst_i128_from_i64(1));
      return one ? bin_node(L->m, N_DIV, one, root) : NULL;
    }
  }
  node *n = node_new(L->m, N_DIV); /* non-integer power: opaque atom */
  n->kind = N_POW;
  n->a = base;
  /* Store the folded exponent, not the source tree: "x^(1/3)" arrives as a
   * division node, and keeping that node meant the exact-root folding below
   * never recognised it as the rational 1/3.
   *
   * The sign has to survive: ex_num is the *magnitude*, so e^(-x) stored it
   * and printed as e^(x) — a silent wrong answer, and the worst kind, because
   * the canonical form looked settled. Put the negation back when it came off
   * (n->b is what the printers and the evaluator read). */
  n->b = ex_neg ? un_node(L->m, N_NEG, ex_num) : ex_num;
  n->exp = -1;
  return n;
}

/* `mod` ends an implicit product: "2x mod 7" is (2x) mod 7, not 2*x*mod*7.
 * Seen from parse_unary, the keyword has to look like a stop, not a factor. */
static int at_mod_keyword(lex_t *L) {
  skip_ws(L);
  return word_at(L->s + L->i, "mod");
}

static int starts_primary(lex_t *L) {
  int c = peek(L);
  if (at_mod_keyword(L))
    return 0;
  /* Neither '|' nor a following factor belongs to an implicit product from
   * inside an absolute value: `|x - 1|` would otherwise read the closing bar
   * as the start of another factor. The bar is only a factor start where a
   * primary is expected, which parse_primary handles. */
  return isdigit(c) || c == '.' || c == '(' || isalpha(c) || c == '_';
}

/* Inside `|...|`: the argument runs to the matching bar. Terms and operators
 * are read normally; only the bar itself ends it. */
static node *parse_abs_arg(lex_t *L, int depth) {
  node *left = parse_power(L, depth);
  if (!left)
    return NULL;
  for (;;) {
    int c = peek(L);
    if (c == '*' || c == '/') {
      L->i++;
      node *r = parse_power(L, depth);
      if (!r)
        return NULL;
      left = bin_node(L->m, c == '*' ? N_MUL : N_DIV, left, r);
      continue;
    }
    if (c == '+' || c == '-') {
      L->i++;
      node *r = parse_power(L, depth);
      if (!r)
        return NULL;
      left = bin_node(L->m, N_ADD, left, c == '+' ? r : un_node(L->m, N_NEG, r));
      continue;
    }
    if (isdigit(c) || c == '.' || c == '(' || isalpha(c) || c == '_') {
      node *r = parse_power(L, depth);
      if (!r)
        return NULL;
      left = bin_node(L->m, N_MUL, left, r);
      continue;
    }
    return left; /* the closing '|' */
  }
}

/* Is the next token a function name (or `mod`)? A bare function application
 * stops there: `sin x cos x` is sin(x)*cos(x), not sin(x*cos(x)). */
static int at_fn_name(lex_t *L) {
  skip_ws(L);
  const char *p = L->s + L->i;
  char w[MAX_NAME];
  size_t k = 0;
  while ((isalnum((unsigned char)*p) || *p == '_') && k + 1 < sizeof w)
    w[k++] = *p++;
  w[k] = 0;
  if (!k)
    return 0;
  if (strcmp(w, "log") == 0 || strcmp(w, "lg") == 0 || strcmp(w, "mod") == 0)
    return 1;
  if (strcmp(w, "min") == 0 || strcmp(w, "max") == 0)
    return 1;
  for (int i = 0; i < F_PI; i++)
    if (strcmp(w, FN_NAME[i]) == 0)
      return 1;
  return 0;
}

/* The argument of a function written without parentheses. Convention carries
 * the application over the run of adjacent factors — numbers, variables and
 * the constants — so `sin 2x` is sin(2x) and `sin 2pi` is sin(2*pi), which is
 * how textbooks write them. It stops at an operator, at `mod`, and at another
 * function name, so `sin x + 1` is sin(x)+1 and `sin x cos x` is
 * sin(x)*cos(x). Reading `sin 2x` as sin(2)*x — one power and then a product
 * outside the call — was a wrong answer that looked settled. */
static node *parse_bare_arg(lex_t *L, int depth) {
  node *arg = parse_power(L, depth + 1);
  if (!arg)
    return NULL;
  for (;;) {
    int c = peek(L);
    node *next;
    if (isdigit(c) || c == '.') {
      next = parse_number(L);
    } else if (isalpha(c) || c == '_') {
      if (at_fn_name(L))
        return arg;
      next = parse_power(L, depth + 1);
    } else {
      return arg;
    }
    if (!next)
      return NULL;
    arg = bin_node(L->m, N_MUL, arg, next);
  }
}

/* One multiplicative level: explicit '*', '/', implicit products, and the
 * `mod` keyword all bind the same way and associate left to right, which is
 * how the notation is read. */
static node *parse_term(lex_t *L, int depth) {
  node *left = parse_power(L, depth);
  if (!left)
    return NULL;
  for (;;) {
    /* `mod` is a keyword, not a variable: "2^100 mod 1000" is
     * (2^100) mod 1000, the way it is written. */
    skip_ws(L); /* word_at() looks at the raw buffer, not through peek() */
    if (word_at(L->s + L->i, "mod")) {
      L->i += 3;
      node *r = parse_power(L, depth);
      if (!r)
        return NULL;
      left = bin_node(L->m, N_MOD, left, r);
      continue;
    }
    int c = peek(L);
    if (c == '*' || c == '/') {
      L->i++;
      node *r = parse_power(L, depth);
      if (!r)
        return NULL;
      left = bin_node(L->m, c == '*' ? N_MUL : N_DIV, left, r);
      continue;
    }
    if (!starts_primary(L))
      return left;
    /* Two numeric literals with nothing but space between them are not a
     * product: "1 000" is a thousand separator written the European way, and
     * reading it as 1*000 = 0 produced a settled-looking zero. There is no
     * reading of it this kernel can justify, so it is refused rather than
     * guessed. `2x`, `2(x+1)` and `2 sin x` are untouched: they start with a
     * letter or a bracket. */
    int c2 = peek(L);
    if (isdigit(c2) || c2 == '.') {
      size_t at = L->i;
      while (at > 0 && (L->s[at - 1] == ' ' || L->s[at - 1] == '\t'))
        at--;
      if (at > 0 && (isdigit((unsigned char)L->s[at - 1]) || L->s[at - 1] == '.')) {
        fail(L, "two numbers with only a space between them: write an "
                "operator, or remove the space");
        return NULL;
      }
    }
    node *right = parse_power(L, depth);
    if (!right)
      return NULL;
    left = bin_node(L->m, N_MUL, left, right); /* implicit product */
  }
}

static node *parse_expr(lex_t *L, int depth) {
  if (depth > MAX_DEPTH) {
    fail(L, "expression nested too deeply");
    return NULL;
  }
  node *left = parse_term(L, depth);
  if (!left)
    return NULL;
  for (;;) {
    int c = peek(L);
    if (c != '+' && c != '-')
      return left;
    L->i++;
    node *r = parse_term(L, depth);
    if (!r)
      return NULL;
    left = bin_node(L->m, N_ADD, left,
                    c == '+' ? r : un_node(L->m, N_NEG, r));
  }
}

/* One superscript digit, or the superscript minus. Returns the number of bytes
 * consumed and sets *d to 0..9, or -1 for the minus sign, and 0 when p is not
 * a superscript at all. Superscripts are UTF-8 in two shapes: ¹²³ live in
 * Latin-1 Supplement (C2 B9/B2/B3), the rest in U+2070..U+207B (E2 81 Bx). */
static int superscript_at(const unsigned char *p, int *d) {
  if (p[0] == 0xC2 && (p[1] == 0xB9 || p[1] == 0xB2 || p[1] == 0xB3)) {
    *d = p[1] == 0xB9 ? 1 : p[1] == 0xB2 ? 2 : 3;
    return 2;
  }
  if (p[0] == 0xE2 && p[1] == 0x81) {
    if (p[2] == 0xBB) { /* ⁻ */
      *d = -1;
      return 3;
    }
    if (p[2] == 0xB0) { /* ⁰ */
      *d = 0;
      return 3;
    }
    if (p[2] >= 0xB4 && p[2] <= 0xB9) { /* ⁴..⁹ */
      *d = 4 + (p[2] - 0xB4);
      return 3;
    }
  }
  return 0;
}

/* Ordinary notation -> this kernel's syntax, before anything is parsed.
 * Every substitution below has exactly one reading, which is why they can be
 * done textually instead of guessed at:
 *   `**`   -> `^`      Python/Excel habit
 *   `x²`   -> `x^2`    superscript digits, including ⁻ for a negative one
 *   `π`    -> `pi`     `√` -> `sqrt`, `−` -> `-`, `×·` -> `*`, `÷` -> `/`
 *   `{…}`  -> `(…)`    braces are grouping, the kernel has no sets
 * The characters in the third line are what a formula looks like after it has
 * been copied out of a document or typed on a phone keyboard; refusing them
 * was the single most common way a real expression failed to parse. Nothing
 * here decides what an expression *means* — the parse tree still does, and a
 * symbol this kernel does not know is still refused by name.
 * malloc'd; NULL on OOM. */
static char *normalise_input(const char *s) {
  cst_buf_t b = {0};
  for (const char *p = s; *p;) {
    const unsigned char *u = (const unsigned char *)p;
    if (p[0] == '*' && p[1] == '*') {
      cst_buf_puts(&b, "^");
      p += 2;
      continue;
    }
    int d = 0, n = superscript_at(u, &d);
    if (n) {
      /* A whole run of superscripts is one exponent: x²³ is x^23, x⁻¹ is
       * x^(-1). Parenthesising always keeps a multi-digit or signed run from
       * being read as ^2 followed by a stray 3. */
      char digits[24];
      size_t nd = 0;
      int neg = 0;
      while (n) {
        if (d < 0)
          neg = 1;
        else if (nd + 1 < sizeof digits)
          digits[nd++] = (char)('0' + d);
        p += n;
        n = superscript_at((const unsigned char *)p, &d);
      }
      if (neg && !nd)
        digits[nd++] = '1'; /* a bare ⁻ means ^(-1) */
      digits[nd] = 0;
      if (nd == 1 && !neg) {
        cst_buf_printf(&b, "^%s", digits);
      } else {
        cst_buf_printf(&b, "^(%s%s)", neg ? "-" : "", digits);
      }
      continue;
    }
    /* Single-character symbols, each with one meaning. */
    if (u[0] == 0xCF && u[1] == 0x80) { /* π U+03C0 */
      cst_buf_puts(&b, "pi");
      p += 2;
      continue;
    }
    if (u[0] == 0xE2 && u[1] == 0x88 && u[2] == 0x9A) { /* √ U+221A */
      /* `sqrt 2` and `sqrt (x+1)` both parse: the no-paren form takes one
       * power as its argument, so the trailing space is what makes √x² come
       * out as sqrt(x²) rather than sqrt(x)². */
      cst_buf_puts(&b, "sqrt ");
      p += 3;
      continue;
    }
    if (u[0] == 0xE2 && u[1] == 0x88 && u[2] == 0x92) { /* − U+2212 */
      cst_buf_puts(&b, "-");
      p += 3;
      continue;
    }
    if (u[0] == 0xC3 && (u[1] == 0x97 || u[1] == 0xB7)) { /* × U+00D7, ÷ U+00F7 */
      cst_buf_puts(&b, u[1] == 0x97 ? "*" : "/");
      p += 2;
      continue;
    }
    if (u[0] == 0xC2 && u[1] == 0xB7) { /* · U+00B7 */
      cst_buf_puts(&b, "*");
      p += 2;
      continue;
    }
    if (u[0] == 0xE2 && u[1] == 0x8B && u[2] == 0x85) { /* ⋅ U+22C5 */
      cst_buf_puts(&b, "*");
      p += 3;
      continue;
    }
    if (p[0] == '{') {
      cst_buf_puts(&b, "(");
      p++;
      continue;
    }
    if (p[0] == '}') {
      cst_buf_puts(&b, ")");
      p++;
      continue;
    }
    cst_buf_append(&b, p, 1);
    p++;
  }
  return cst_buf_steal(&b);
}

static node *parse_all(cst_math_t *m, const char *text) {
  lex_t L;
  memset(&L, 0, sizeof L);
  /* The normalised text has to outlive the parse: node_key() caches the text
   * of atoms, and an atom pointing into freed memory would print garbage
   * later. Handing it to the kernel's arena means it is freed with everything
   * else in cst_math_free(). */
  char *norm = normalise_input(text);
  if (!norm) {
    snprintf(m->err, sizeof m->err, "out of memory");
    return NULL;
  }
  {
    size_t n = strlen(norm) + 1;
    char *kept = (char *)m_get(m, n);
    if (!kept) {
      free(norm);
      snprintf(m->err, sizeof m->err, "out of memory");
      return NULL;
    }
    memcpy(kept, norm, n);
    free(norm);
    L.s = kept;
  }
  L.m = m;
  m->err[0] = 0;
  node *n = parse_expr(&L, 0);
  if (!n)
    return NULL;
  skip_ws(&L);
  if (L.s[L.i]) {
    snprintf(m->err, sizeof m->err, "trailing input at offset %zu (\"%.16s\")",
             L.i, L.s + L.i);
    return NULL;
  }
  return n;
}

/* ---------- monomials and polynomials ---------- */

static void poly_init(poly *p) { memset(p, 0, sizeof *p); }

static atom *atom_new(cst_math_t *m, node *base, rat_t exp) {
  atom *a = (atom *)m_get(m, sizeof *a);
  if (!a)
    return NULL;
  a->base = base;
  a->exp = exp;
  a->key = node_key(m, base);
  a->vname = base->kind == N_VAR && base->var >= 0 && base->var < m->nvars
                 ? m_text(m, m->vars[base->var])
                 : NULL;
  return a;
}

/* Canonical atom order: variables by index first, then everything else by
 * its printed form. Printing and like-term merging share this one order, so
 * the same multiset always prints the same bytes. */
static int atom_rank(const atom *a) { return a->base->kind == N_VAR ? 0 : 1; }

static int atom_cmp_key(const atom *x, const atom *y) {
  int rx = atom_rank(x), ry = atom_rank(y);
  if (rx != ry)
    return rx - ry;
  if (!rx) {
    /* By NAME, not by index: the index is the order of first appearance, so
     * ordering by it made `u + v` and `v + u` two different canonical texts
     * for one function, and `simplify` was not idempotent. equiv does not see
     * it (it compares values), but an agent that copies the printed line
     * carries a different expression forward. */
    const char *xn = x->vname ? x->vname : "";
    const char *yn = y->vname ? y->vname : "";
    int c = strcmp(xn, yn);
    if (c)
      return c;
    return x->base->var - y->base->var;
  }
  return strcmp(x->key, y->key);
}

static int atom_same(const atom *x, const atom *y) {
  if (atom_rank(x) != atom_rank(y))
    return 0;
  if (!atom_rank(x))
    return x->base->var == y->base->var;
  return strcmp(x->key, y->key) == 0;
}

static atom *atom_mul(cst_math_t *m, atom *x, atom *y) {
  atom *head = NULL, **tail = &head;
  atom *a = x, *b = y;
  while (a || b) {
    int take_a;
    if (!a)
      take_a = 0;
    else if (!b)
      take_a = 1;
    else
      take_a = atom_cmp_key(a, b) <= 0;
    if (take_a && b && a && atom_same(a, b)) {
      rat_t e;
      if (rat_add(a->exp, b->exp, &e) != 0)
        return NULL;
      if (!rat_zero(e)) {
        atom *c = atom_new(m, a->base, e);
        if (!c)
          return NULL;
        *tail = c;
        tail = &c->next;
      }
      a = a->next;
      b = b->next;
      continue;
    }
    atom *src = take_a ? a : b;
    atom *c = atom_new(m, src->base, src->exp);
    if (!c)
      return NULL;
    *tail = c;
    tail = &c->next;
    if (take_a)
      a = a->next;
    else
      b = b->next;
  }
  return head;
}

/* The same monomial with every exponent divided out: what a divisor
 * contributes to a quotient. NULL means the exponent arithmetic overflowed. */
static atom *neg_exps(cst_math_t *m, atom *a) {
  atom *head = NULL, **tail = &head;
  for (; a; a = a->next) {
    rat_t e;
    e.n = cst_i128_neg(a->exp.n);
    e.d = a->exp.d;
    atom *c = atom_new(m, a->base, e);
    if (!c)
      return NULL;
    *tail = c;
    tail = &c->next;
  }
  return head;
}

/* True when the product of two monomials really is the empty monomial, i.e.
 * every exponent cancels. Only called after atom_mul has returned NULL,
 * because that NULL means either "nothing left" or "allocation failed" and the
 * two need different answers from the caller. Exponents ADD: x^(1/2) and
 * x^(-1/2) meet to give zero. */
static int mono_cancels(atom *x, atom *y) {
  for (atom *a = x; a; a = a->next) {
    rat_t sum = a->exp;
    for (atom *b = y; b; b = b->next)
      if (atom_same(a, b)) {
        if (rat_add(sum, b->exp, &sum) != 0)
          return 0;
        break;
      }
    if (!rat_zero(sum))
      return 0;
  }
  for (atom *b = y; b; b = b->next) {
    int seen = 0;
    for (atom *a = x; a; a = a->next)
      if (atom_same(a, b)) {
        seen = 1;
        break;
      }
    if (!seen)
      return 0;
  }
  return 1;
}

/* Monomial product, distinguishing the empty product (out = NULL, returns 0)
 * from an allocation failure (returns -1). */
static int mono_mul(cst_math_t *m, atom *x, atom *y, atom **out) {
  *out = atom_mul(m, x, y);
  if (*out)
    return 0;
  return mono_cancels(x, y) ? 0 : -1;
}

/* x^a * x^-b: the numerator's exponents minus the divisor's. */
static int mono_divide(cst_math_t *m, atom *num, atom *den, atom **out) {
  atom *neg = neg_exps(m, den);
  if (den && !neg)
    return -1;
  return mono_mul(m, num, neg, out);
}

/* Append a domain restriction, skipping one that is already recorded: the
 * same division is reached from several internal passes over one expression,
 * and "x != 0; x != 0" reads like two holes instead of one. */
static void cond_note(cst_math_t *m, const char *text) {
  if (!text || !*text || strstr(m->cond, text))
    return;
  size_t used = strlen(m->cond);
  if (!used)
    snprintf(m->cond, sizeof m->cond, "%s", text);
  else if (used + 3 < sizeof m->cond)
    snprintf(m->cond + used, sizeof m->cond - used, "; %s", text);
}

/* Dividing by a power of v is only legal where v != 0. Folding the quotient
 * into negative exponents hides that, so record it on the way through. */
static void record_div_condition(cst_math_t *m, int var) {
  char t[MAX_NAME + 8];
  snprintf(t, sizeof t, "%s != 0", m->vars[var]);
  cond_note(m, t);
}

static int atom_equal(const atom *x, const atom *y) {
  while (x && y) {
    if (!cst_i128_eq(x->exp.n, y->exp.n) || !cst_i128_eq(x->exp.d, y->exp.d) || !atom_same(x, y))
      return 0;
    x = x->next;
    y = y->next;
  }
  return !x && !y;
}

/* Exact order on rationals; the long-double fallback only fires when the
 * cross multiplication overflows, where it still orders consistently. */
static int rat_cmp(rat_t a, rat_t b) {
  i128 l, r;
  if (i128_mul(a.n, b.d, &l) == 0 && i128_mul(b.n, a.d, &r) == 0)
    return cst_i128_cmp(l, r) < 0 ? -1 : cst_i128_cmp(l, r) > 0;
  long double la = rat_ld(a), lb = rat_ld(b);
  return la < lb ? -1 : la > lb;
}

static rat_t mono_degree(const atom *a);

/* Graded lexicographic: higher total degree first, and at equal degree the
 * higher power of the earliest variable first — so x^2, x*y, y^2 instead of
 * an order that depends on how the product happened to be built. */
static int mono_cmp(const atom *a, const atom *b) {
  int c0 = rat_cmp(mono_degree(b), mono_degree(a));
  if (c0)
    return c0;
  const atom *x = a, *y = b;
  while (x && y) {
    int c = atom_cmp_key(x, y);
    if (c)
      return c;
    int ce = rat_cmp(y->exp, x->exp);
    if (ce)
      return ce;
    x = x->next;
    y = y->next;
  }
  if (x)
    return 1;
  if (y)
    return -1;
  return 0;
}

static rat_t mono_degree(const atom *a) {
  rat_t d = rat_i(cst_i128_from_i64(0));
  for (; a; a = a->next)
    if (rat_add(d, a->exp, &d) != 0)
      return rat_i(cst_i128_from_i64(0)); /* overflow: this value only orders terms */
  return d;
}

static term *term_new(cst_math_t *m, rat_t c, atom *mono) {
  term *t = (term *)m_get(m, sizeof *t);
  if (!t)
    return NULL;
  t->coef = c;
  t->mono = mono;
  return t;
}

static void poly_push(poly *p, term *t) {
  t->next = NULL;
  if (!p->head)
    p->head = p->tail = t;
  else {
    p->tail->next = t;
    p->tail = t;
  }
  p->n++;
}

/* Merge same-monomial terms (after sorting, so adjacent) and drop zeros. */
static int term_cmp_qsort(const void *pa, const void *pb) {
  const term *a = *(term *const *)pa, *b = *(term *const *)pb;
  return mono_cmp(a->mono, b->mono);
}

static int poly_combine(cst_math_t *m, poly *p) {
  if (p->n <= 1) {
    if (p->n == 1 && rat_zero(p->head->coef)) {
      p->head = p->tail = NULL;
      p->n = 0;
    }
    return 0;
  }
  term **arr = (term **)m_get(m, (size_t)p->n * sizeof *arr);
  if (!arr)
    return -1;
  int i = 0;
  for (term *t = p->head; t; t = t->next)
    arr[i++] = t;
  qsort(arr, (size_t)p->n, sizeof *arr, term_cmp_qsort);
  poly out;
  poly_init(&out);
  for (int k = 0; k < p->n; k++) {
    term *t = arr[k];
    if (out.tail && atom_equal(out.tail->mono, t->mono)) {
      rat_t s;
      if (rat_add(out.tail->coef, t->coef, &s) != 0) {
        snprintf(m->err, sizeof m->err,
                 "exact coefficients overflowed while combining like terms; "
                 "answer refused rather than rounded");
        return -1;
      }
      out.tail->coef = s;
      continue;
    }
    t->next = NULL;
    poly_push(&out, t);
  }
  /* drop zero coefficients */
  term **link = &out.head;
  out.tail = NULL;
  int n = 0;
  while (*link) {
    term *t = *link;
    if (rat_zero(t->coef)) {
      *link = t->next;
      continue;
    }
    out.tail = t;
    n++;
    link = &t->next;
  }
  out.n = n;
  *p = out;
  return 0;
}

static node *canon_node(cst_math_t *m, node *n);

/* Which variables a tree mentions (used by the exact-substitution path). */
static void collect_vars(node *n, int *seen, int *maxv);

static int poly_from_node(cst_math_t *m, node *n, poly *out);

static int poly_mul(cst_math_t *m, poly *x, poly *y, poly *out) {
  poly_init(out);
  for (term *a = x->head; a; a = a->next) {
    for (term *b = y->head; b; b = b->next) {
      term *t = term_new(m, rat_i(cst_i128_from_i64(0)), NULL);
      if (!t)
        return -1;
      if (rat_mul(a->coef, b->coef, &t->coef) != 0) {
        snprintf(m->err, sizeof m->err,
                 "exact coefficients overflowed in a product");
        return -1;
      }
      /* mono_mul, not atom_mul: when x^(1/2) meets x^(-1/2) the product is the
       * empty monomial, which is a real answer, not an allocation failure.
       * Reading it as failure is what made `x*1/x` simplify to 1 while
       * `1/x*x` refused to decide. */
      if (mono_mul(m, a->mono, b->mono, &t->mono) != 0)
        return -1;
      poly_push(out, t);
      if (out->n > MAX_TERMS) {
        snprintf(m->err, sizeof m->err,
                 "expansion exceeded %d terms; left unexpanded", MAX_TERMS);
        return -1;
      }
    }
  }
  return poly_combine(m, out);
}

/* A whole subtree that has no polynomial expansion of its own (a division by
 * a non-constant, a non-integer power) becomes a single opaque atom. Only its
 * children are canonicalised: canonicalising the node itself would re-enter
 * this function forever. */
static node *atom_base(cst_math_t *m, node *n) {
  node *a = n->a ? canon_node(m, n->a) : NULL;
  node *b = n->b ? canon_node(m, n->b) : NULL;
  if ((n->a && !a) || (n->b && !b))
    return NULL;
  switch (n->kind) {
  case N_DIV:
    return bin_node(m, N_DIV, a, b);
  case N_MOD:
    /* Keep the operands canonical so "x mod (1+1)" keys as "x mod 2". */
    return bin_node(m, N_MOD, a, b);
  case N_POW: {
    /* (x^p)^q = x^(p*q) when both exponents are numbers: (x^(1/3))^3 is x,
     * not an atom called "x^(1/3), cubed". Without this the kernel returned
     * the nested power unchanged, so an overlap function raised to a power —
     * and every identity that cancels the two — could not be simplified. */
    if (a && b && b->kind == N_NUM && a->kind == N_POW && a->b &&
        a->b->kind == N_NUM) {
      rat_t e;
      if (rat_mul(a->b->num, b->num, &e) == 0) {
        node *ea = num_node(m, e);
        if (!ea)
          return NULL;
        if (cst_i128_eq(e.d, cst_i128_from_i64(1)) &&
            cst_i128_cmp(e.n, cst_i128_from_i64(0)) > 0 &&
            cst_i128_cmp(e.n, cst_i128_from_i64(MAX_INT_EXP)) <= 0)
          return pow_node(m, a->a, cst_i128_to_int(e.n));
        node *p = node_new(m, N_POW);
        if (!p)
          return NULL;
        p->a = a->a;
        p->b = ea;
        p->exp = -1;
        return p;
      }
    }
    node *p = node_new(m, N_POW);
    if (!p)
      return NULL;
    p->a = a;
    p->b = b;
    p->exp = b && b->kind == N_NUM && rat_integer(b->num) && (cst_i128_cmp(b->num.n, cst_i128_from_i64(0)) > 0) &&
                     cst_i128_cmp(b->num.n, cst_i128_from_i64(MAX_INT_EXP)) <= 0
                 ? cst_i128_to_int(b->num.n)
                 : -1;
    return p;
  }
  default:
    return n;
  }
}

static term *opaque_term(cst_math_t *m, node *n) {
  node *base = atom_base(m, n);
  if (!base)
    return NULL;
  atom *a = atom_new(m, base, rat_i(cst_i128_from_i64(1)));
  if (!a)
    return NULL;
  return term_new(m, rat_i(cst_i128_from_i64(1)), a);
}

/* Exact trig values at rational multiples of pi: sin(pi) = 0, cos(pi) = -1,
 * sin(pi/2) = 1, cos(pi/2) = 0. Without these the kernel answers `sin(pi)` with
 * the floating literal 1.2246e-16 — not a rounding detail but a different
 * number, and one a derivation will happily write down as "≈ 0" and then treat
 * as if it had been proven zero. Only the quarter turns are tabulated; that is
 * all a derivation needs to kill a boundary term, and a partial table that
 * refuses the rest is better than a general sin(pi*q) machine that would have
 * to approximate sqrt(3)/2 on the way.
 *
 * Returns 1 and sets *out when the argument was k*pi for a known k, 0 otherwise
 * (in which case the atom stays as it is). */
static int pi_multiple(const node *arg, rat_t *k) {
  /* arg is one of: pi, pi/c, (a/b)*pi, pi*a/b, -pi, ... The canonical form
   * always puts the constant factor first, so peel a coefficient off the
   * product and a divisor off the quotient. */
  if (arg->kind == N_FUNC && arg->fn == F_PI) {
    *k = rat_i(cst_i128_from_i64(1));
    return 1;
  }
  if (arg->kind == N_MUL && arg->a && arg->b) {
    if (arg->a->kind == N_NUM && arg->b->kind == N_FUNC && arg->b->fn == F_PI) {
      *k = arg->a->num;
      return 1;
    }
    return 0;
  }
  if (arg->kind == N_DIV && arg->a && arg->b && arg->b->kind == N_NUM &&
      !rat_zero(arg->b->num)) {
    rat_t kk;
    if (!pi_multiple(arg->a, &kk))
      return 0;
    if (rat_div(kk, arg->b->num, k) != 0)
      return 0;
    return 1;
  }
  if (arg->kind == N_NEG && arg->a) {
    rat_t kk;
    if (!pi_multiple(arg->a, &kk))
      return 0;
    kk.n = cst_i128_neg(kk.n);
    *k = kk;
    return 1;
  }
  return 0;
}

/* sin/cos at k*pi, for the angles whose value is exactly rational. Only those:
 * sin(pi/3) is sqrt(3)/2, which this table must leave alone rather than
 * round. The entries are stored as rationals so a value like 1/2 comes out
 * exact instead of as the floating literal 0.5. *known stays 0 for anything
 * not tabulated. */
static void trig_exact_at_pi(int fn, rat_t k, rat_t *out, int *known) {
  /* Reduce k modulo 2, so one table covers every turn. */
  rat_t two = rat_i(cst_i128_from_i64(2)), q, r;
  if (rat_div(k, two, &q) == 0) {
    i128 whole = cst_i128_div(q.n, q.d); /* truncating division; sign handled below */
    rat_t w = rat_i(whole);
    if (rat_mul(w, two, &r) == 0 && rat_sub(k, r, &k) != 0)
      return;
  }
  /* k in (-2, 2). Only the rational-valued angles appear; sin/cos are stored
   * separately because they differ at the sixths. */
  static const struct {
    long n, d;
    int has_sin, has_cos;
    long sin_n, sin_d, cos_n, cos_d;
  } T[] = {
      /* 0 */ {0, 1, 1, 1, 0, 1, 1, 1},
      /* pi/6:  sin = 1/2, cos = sqrt(3)/2 (not rational) */
      {1, 6, 1, 0, 1, 2, 0, 1},
      /* pi/3:  cos = 1/2, sin = sqrt(3)/2 */
      {1, 3, 0, 1, 0, 1, 1, 2},
      /* pi/2:  sin = 1, cos = 0 */
      {1, 2, 1, 1, 1, 1, 0, 1},
      /* pi:    sin = 0, cos = -1 */
      {1, 1, 1, 1, 0, 1, -1, 1},
      /* 3pi/2: sin = -1, cos = 0 */
      {3, 2, 1, 1, -1, 1, 0, 1},
      /* 5pi/6: sin = 1/2, cos = -sqrt(3)/2 */
      {5, 6, 1, 0, 1, 2, 0, 1},
      /* 2pi/3: cos = -1/2, sin = sqrt(3)/2 */
      {2, 3, 0, 1, 0, 1, -1, 2},
      /* the negatives of the above */
      {-1, 6, 1, 0, -1, 2, 0, 1},
      {-1, 3, 0, 1, 0, 1, 1, 2},
      {-1, 2, 1, 1, -1, 1, 0, 1},
      {-1, 1, 1, 1, 0, 1, -1, 1},
      {-3, 2, 1, 1, 1, 1, 0, 1},
      {-5, 6, 1, 0, -1, 2, 0, 1},
      {-2, 3, 0, 1, 0, 1, -1, 2},
  };
  for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
    if (!cst_i128_eq(k.n, cst_i128_from_i64(T[i].n)) || !cst_i128_eq(k.d, cst_i128_from_i64(T[i].d)))
      continue;
    int want_sin = (fn == F_SIN || fn == F_TAN);
    if (want_sin && !T[i].has_sin)
      return;
    if (fn == F_COS && !T[i].has_cos)
      return;
    if (fn == F_TAN) {
      /* tan = sin/cos, exact only when the cosine is rational and non-zero. */
      if (!T[i].has_cos || T[i].cos_n == 0)
        return;
      rat_t sn, cs;
      rat_norm(&sn, cst_i128_from_i64(T[i].sin_n), cst_i128_from_i64(T[i].sin_d));
      rat_norm(&cs, cst_i128_from_i64(T[i].cos_n), cst_i128_from_i64(T[i].cos_d));
      if (rat_div(sn, cs, out) != 0)
        return;
      *known = 1;
      return;
    }
    if (fn == F_SIN) {
      rat_norm(out, cst_i128_from_i64(T[i].sin_n), cst_i128_from_i64(T[i].sin_d));
      *known = 1;
      return;
    }
    rat_norm(out, cst_i128_from_i64(T[i].cos_n), cst_i128_from_i64(T[i].cos_d));
    *known = 1;
    return;
  }
}

static int poly_from_node(cst_math_t *m, node *n, poly *out) {
  poly_init(out);
  switch (n->kind) {
  case N_NUM: {
    term *t = term_new(m, n->num, NULL);
    if (!t)
      return -1;
    poly_push(out, t);
    return 0;
  }
  case N_VAR: {
    atom *a = atom_new(m, n, rat_i(cst_i128_from_i64(1)));
    term *t = a ? term_new(m, rat_i(cst_i128_from_i64(1)), a) : NULL;
    if (!t)
      return -1;
    poly_push(out, t);
    return 0;
  }
  case N_FUNC: {
    /* A function applied to an exact rational is often exactly rational
     * (sin 0, cos 0, exp 0, ln 1, sqrt of a perfect square). Folding these is
     * what lets "the boundary term vanishes because sin 0 = 0" be verified
     * instead of asserted. */
    if (n->fn != F_PI && n->fn != F_E && n->a) {
      node *arg = canon_node(m, n->a);
      if (!arg)
        return -1;
      /* ln(e) is exactly 1: e is not a rational, so the rational path below
       * never sees it, and leaving it unfolded made every exponential
       * derivative print as `e^x * ln(e)` — true, but a reader has to do a
       * step the kernel should have done. */
      if (n->fn == F_LN && arg->kind == N_FUNC && arg->fn == F_E) {
        term *t = term_new(m, rat_i(cst_i128_from_i64(1)), NULL);
        if (!t)
          return -1;
        poly_push(out, t);
        return 0;
      }
      rat_t r = rat_make(cst_i128_from_i64(0), cst_i128_from_i64(1));
      int have = arg->kind == N_NUM;
      if (have) {
        r = arg->num;
      } else if (arg->kind != N_FUNC) {
        /* A compound argument is a known rational only when it expands to a
         * single constant term. An *empty* polynomial means it cancelled to
         * 0, which is a different fact from "the argument is not a number":
         * conflating them made sqrt(2) evaluate to 0. */
        poly ap;
        if (poly_from_node(m, arg, &ap) == 0 && poly_combine(m, &ap) == 0) {
          if (ap.n == 1 && !ap.head->mono) {
            have = 1;
            r = ap.head->coef;
          }
        }
      }
      if (have) {
        rat_t exact;
        int known = 1;
        switch (n->fn) {
        case F_SIN:
        case F_TAN:
          if (rat_zero(r)) exact = rat_i(cst_i128_from_i64(0)); else known = 0;
          break;
        case F_COS:
          if (rat_zero(r)) exact = rat_i(cst_i128_from_i64(1)); else known = 0;
          break;
        case F_EXP:
          if (rat_zero(r)) exact = rat_i(cst_i128_from_i64(1)); else known = 0;
          break;
        case F_LN:
          if (cst_i128_eq(r.n, cst_i128_from_i64(1)) && cst_i128_eq(r.d, cst_i128_from_i64(1))) exact = rat_i(cst_i128_from_i64(0)); else known = 0;
          break;
        case F_ABS:
          exact.n = i128_abs(r.n);
          exact.d = r.d;
          break;
        case F_SQRT: {
          i128 sn = cst_i128_from_i64(0), sd = cst_i128_from_i64(0);
          if ((cst_i128_cmp(r.n, cst_i128_from_i64(0)) > 0) && i128_sqrt(r.n, &sn) == 0 &&
              i128_sqrt(r.d, &sd) == 0 && cst_i128_eq(cst_i128_mul_expr(sn, sn), r.n) && cst_i128_eq(cst_i128_mul_expr(sd, sd), r.d)) {
            rat_norm(&exact, sn, sd);
          } else {
            known = 0;
          }
          break;
        }
        default:
          known = 0;
          break;
        }
        if (known) {
          term *t = term_new(m, exact, NULL);
          if (!t)
            return -1;
          poly_push(out, t);
          return 0;
        }
      }
      /* Not a rational argument — but it may be an exact multiple of pi, which
       * has a tabulated value. This has to sit outside the `have` block on
       * purpose: pi is not a rational, so the rational path never sees it, and
       * keeping the check inside there left sin(pi) at the floating literal
       * 1.2e-16. */
      if (n->fn == F_SIN || n->fn == F_COS || n->fn == F_TAN) {
        rat_t k, exact;
        int known = 0;
        if (pi_multiple(arg, &k))
          trig_exact_at_pi(n->fn, k, &exact, &known);
        if (known) {
          term *t = term_new(m, exact, NULL);
          if (!t)
            return -1;
          poly_push(out, t);
          return 0;
        }
      }
      if (arg->kind == N_FUNC || arg->kind == N_NUM || arg->kind == N_VAR) {
        node *base = func_node(m, n->fn, arg);
        if (!base)
          return -1;
        atom *a = atom_new(m, base, rat_i(cst_i128_from_i64(1)));
        term *t = a ? term_new(m, rat_i(cst_i128_from_i64(1)), a) : NULL;
        if (!t)
          return -1;
        poly_push(out, t);
        return 0;
      }
    }
    if (n->fn == F_PI || n->fn == F_E) {
      atom *a = atom_new(m, n, rat_i(cst_i128_from_i64(1)));
      term *t = a ? term_new(m, rat_i(cst_i128_from_i64(1)), a) : NULL;
      if (!t)
        return -1;
      poly_push(out, t);
      return 0;
    }
    node *arg = canon_node(m, n->a);
    if (!arg)
      return -1;
    /* sqrt(g) is g^(1/2) — one factor, one exponent. Keeping it as a function
     * atom made sqrt(x) and x^(1/2) two different symbols, so sqrt(x)/sqrt(x)
     * could not cancel and d/dx x^(-1/2) came back as a nested fraction that
     * nothing could flatten. The two agree over the reals wherever g >= 0,
     * which is the domain this kernel works on; the square root of a negative
     * is refused by the evaluator rather than rewritten here. */
    if (n->fn == F_SQRT) {
      atom *s = atom_new(m, arg, (rat_t){cst_i128_from_i64(1), cst_i128_from_i64(2)});
      term *st = s ? term_new(m, rat_i(cst_i128_from_i64(1)), s) : NULL;
      if (!st)
        return -1;
      poly_push(out, st);
      return 0;
    }
    /* |.| is even, so |x-y| and |y-x| are the same function. Without
     * normalising the argument's sign the two spellings stayed distinct
     * atoms, and `equiv` answered UNDECIDED for an identity the kernel had
     * completely — the one answer it must never give for something it can
     * prove. min and max are written with |.|, so this is the difference
     * between "min(u,v) = min(v,u) is undecided" and "identical". */
    if (n->fn == F_ABS) {
      poly ap;
      if (poly_from_node(m, arg, &ap) == 0 && poly_combine(m, &ap) == 0 &&
          ap.n > 0 && rat_neg(ap.head->coef)) {
        node *neg = un_node(m, N_NEG, arg);
        node *flipped = neg ? canon_node(m, neg) : NULL;
        if (flipped)
          arg = flipped;
      }
    }
    node *base = func_node(m, n->fn, arg);
    if (!base)
      return -1;
    atom *a = atom_new(m, base, rat_i(cst_i128_from_i64(1)));
    term *t = a ? term_new(m, rat_i(cst_i128_from_i64(1)), a) : NULL;
    if (!t)
      return -1;
    poly_push(out, t);
    return 0;
  }
  case N_ADD: {
    poly x, y;
    if (poly_from_node(m, n->a, &x) != 0)
      return -1;
    if (poly_from_node(m, n->b, &y) != 0)
      return -1;
    *out = x;
    if (!out->head)
      out->head = y.head;
    else
      out->tail->next = y.head;
    if (y.head)
      out->tail = y.tail;
    out->n += y.n;
    return 0;
  }
  case N_NEG: {
    if (poly_from_node(m, n->a, out) != 0)
      return -1;
    for (term *t = out->head; t; t = t->next)
      if (rat_mul(t->coef, rat_i(cst_i128_from_i64(-1)), &t->coef) != 0) {
        snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
        return -1;
      }
    return 0;
  }
  case N_MUL: {
    poly x, y, r;
    if (poly_from_node(m, n->a, &x) != 0)
      return -1;
    if (poly_from_node(m, n->b, &y) != 0)
      return -1;
    if (poly_mul(m, &x, &y, &r) != 0)
      return -1;
    *out = r;
    return 0;
  }
  case N_DIV: {
    poly d;
    if (poly_from_node(m, n->b, &d) != 0)
      return -1;
    /* 0 divided by anything is 0 wherever the divisor is defined. Without this
     * the division stays opaque, so a derivative that should fold to 0 comes
     * back as "0/(2*sqrt(2))" — true, but not a form anyone wants to quote. */
    poly num;
    if (poly_from_node(m, n->a, &num) != 0)
      return -1;
    /* "0" arrives as one term whose coefficient is zero, not as an empty
     * polynomial; combine first so both spellings are seen the same way. */
    if (poly_combine(m, &num) != 0)
      return -1;
    /* The divisor has to be combined too, or `1/(2-1)` arrives as a two-term
     * sum, misses the constant-divisor branch below, and stays an opaque atom
     * that prints its numerator over its denominator verbatim: "1/1". */
    if (poly_combine(m, &d) != 0)
      return -1;
    /* A divisor that combines away to nothing is not "defined somewhere":
     * 1/(x-x) has no value at all. Answering 0 for 0/0 — which the numerator
     * rule below used to do, unconditionally — was this kernel quietly
     * picking one, so the divisor is checked first. */
    if (d.n == 0) {
      snprintf(m->err, sizeof m->err, "division by zero");
      return -1;
    }
    if (!num.n || (num.n == 1 && !num.head->mono && rat_zero(num.head->coef))) {
      poly_init(out);
      return 0;
    }
    if (d.n == 1 && !d.head->mono) {
      rat_t inv;
      if (rat_div(rat_i(cst_i128_from_i64(1)), d.head->coef, &inv) != 0) {
        snprintf(m->err, sizeof m->err, "division by zero");
        return -1;
      }
      if (poly_from_node(m, n->a, out) != 0)
        return -1;
      for (term *t = out->head; t; t = t->next)
        if (rat_mul(t->coef, inv, &t->coef) != 0) {
          snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
          return -1;
        }
      return 0;
    }
    /* Division as a factored bag: a monomial numerator over a monomial
     * divisor is one term whose atom exponents are subtracted, so
     *
     *     sqrt(x) / sqrt(x)   ->  x^(1/2) * x^(-1/2)  =  1
     *     sqrt(x) * 1/sqrt(x) ->  x^(1/2) * x^(-1/2)  =  1
     *
     * arrive at the same place. Without this both sides stayed opaque atoms:
     * the quotient could not cancel, and 1/x*x printed as "x*1/x" while
     * x*1/x printed as "1" — the same expression with two answers depending on
     * which side of a '*' it was written. */
    if (num.n == 1 && d.n == 1) {
      term *nt = num.head, *dt = d.head;
      /* A plain numeric coefficient is the one non-monomial content a term can
       * carry, so the divisor must be a monomial and the numerator either a
       * monomial or a constant: that covers 1/sqrt(x) and 3/x^2 as well as
       * sqrt(x)/sqrt(x). */
      if (nt && dt && dt->mono) {
        rat_t coef;
        atom *mono = NULL;
        if (rat_div(nt->coef, dt->coef, &coef) != 0)
          return -1;
        if (nt->mono) {
          if (mono_divide(m, nt->mono, dt->mono, &mono) != 0)
            return -1;
        } else {
          mono = neg_exps(m, dt->mono);
          if (!mono)
            return -1;
        }
        if (rat_zero(coef))
          poly_init(out);
        else {
          term *t = term_new(m, coef, mono);
          if (!t)
            return -1;
          poly_init(out);
          poly_push(out, t);
        }
        /* A quotient folded into negative exponents no longer shows the
         * divisor, so the restriction it implied has to be recorded here. */
        if (dt->mono->base->kind == N_VAR)
          record_div_condition(m, dt->mono->base->var);
        return 0;
      }
    }
    term *t = opaque_term(m, n);
    if (!t)
      return -1;
    poly_push(out, t);
    return 0;
  }
  case N_MOD: {
    /* Exact only when both sides are integer constants; anything else stays
     * symbolic, because "x mod 7" has no expanded polynomial form. */
    poly x, y;
    if (poly_from_node(m, n->a, &x) != 0)
      return -1;
    if (poly_from_node(m, n->b, &y) != 0)
      return -1;
    /* A constant zero divisor is an error, not a symbolic expression worth
     * keeping: "5 mod 0" has no value and pretending otherwise would let a
     * derivation carry it forward. */
    if (y.n == 1 && !y.head->mono && rat_integer(y.head->coef) &&
        cst_i128_eq(y.head->coef.n, cst_i128_from_i64(0))) {
      snprintf(m->err, sizeof m->err,
               "a remainder needs a non-zero divisor (mod 0)");
      return -1;
    }
    if (x.n == 1 && y.n == 1 && !x.head->mono && !y.head->mono &&
        rat_integer(x.head->coef) && rat_integer(y.head->coef) &&
        !cst_i128_eq(y.head->coef.n, cst_i128_from_i64(0))) {
      i128 a = x.head->coef.n, b = y.head->coef.n;
      if ((cst_i128_cmp(b, cst_i128_from_i64(0)) < 0))
        b = cst_i128_neg(b); /* modulo keeps the sign of the divisor-free remainder */
      i128 r = cst_i128_mod(a, b);
      if ((cst_i128_cmp(r, cst_i128_from_i64(0)) < 0))
        if (cst_i128_add(r, b, &r) != 0)
        r = cst_i128_from_i64(0);
      term *t = term_new(m, rat_i(r), NULL);
      if (!t)
        return -1;
      poly_push(out, t);
      return 0;
    }
    term *t = opaque_term(m, n);
    if (!t)
      return -1;
    poly_push(out, t);
    return 0;
  }
  case N_POW: {
    /* A negative exponent is a reciprocal, so it belongs in the atom's
     * exponent: that is what makes 1/x^2 and x^(-2) the same term instead of
     * two keys that print differently. exp == -1 is also the sentinel for a
     * *symbolic* exponent (e^x, x^y), so the sign has to be read off n->b —
     * treating the sentinel as a real exponent turned e^x into 1/e. */
    if (n->exp < 0) {
      int b_is_num = n->b && n->b->kind == N_NUM;
      int b_is_neg_int = b_is_num && rat_integer(n->b->num) && (cst_i128_cmp(n->b->num.n, cst_i128_from_i64(0)) < 0);
      /* A negative fractional exponent is NOT a negative integer one: reading
       * 8^(-2/3) off the -1 sentinel made it 8^(-1) = 1/8 instead of 1/4. */
      int b_is_neg_frac =
          b_is_num && !rat_integer(n->b->num) && (cst_i128_cmp(n->b->num.n, cst_i128_from_i64(0)) < 0);
      int real_neg = b_is_neg_int;
      if (real_neg) {
        node *base = atom_base(m, n->a);
        atom *a = base ? atom_new(m, base, rat_i(cst_i128_from_int(n->exp))) : NULL;
        term *t = a ? term_new(m, rat_i(cst_i128_from_i64(1)), a) : NULL;
        if (!t)
          return -1;
        poly_push(out, t);
        return 0;
      }
      if (b_is_neg_frac) {
        /* Fold |exponent| first, then take the reciprocal: 8^(-2/3) is
         * 1/(8^(2/3)) = 1/4. Only an exact root qualifies; anything else
         * stays a symbolic power. */
        rat_t mag = n->b->num;
        mag.n = cst_i128_neg(mag.n);
        poly bbase;
        if (poly_from_node(m, n->a, &bbase) == 0 && bbase.n == 1 &&
            !bbase.head->mono) {
          rat_t root, inv;
          if (rat_exact_pow(bbase.head->coef, mag, &root) &&
              rat_div(rat_i(cst_i128_from_i64(1)), root, &inv) == 0) {
            term *t = term_new(m, inv, NULL);
            if (!t)
              return -1;
            poly_push(out, t);
            return 0;
          }
        }
      }
      /* a^(p/q) with a a perfect q-th power is exact: 8^(1/3) = 2, 27^(1/3) =
       * 3, 16^(1/4) = 2. sqrt() always did this; the generic power spelling
       * did not, so 4^(1/2) folded and 8^(1/3) sat there as an atom. */
      if (b_is_num && (cst_i128_cmp(n->b->num.d, cst_i128_from_i64(1)) > 0) && (cst_i128_cmp(n->b->num.n, cst_i128_from_i64(0)) > 0)) {
        poly bbase;
        if (poly_from_node(m, n->a, &bbase) == 0 && bbase.n == 1 &&
            !bbase.head->mono) {
          rat_t val;
          if (rat_exact_pow(bbase.head->coef, n->b->num, &val)) {
            term *t = term_new(m, val, NULL);
            if (!t)
              return -1;
            poly_push(out, t);
            return 0;
          }
        }
      }
      /* (x^p)^q = x^(p*q) for numeric p and q: (x^(1/3))^3 is x. Without
       * this the nested power reached the opaque-atom fallback below, so an
       * overlap function raised to a power — and any identity that cancels
       * the two — could never be simplified. The base's own canonical form is
       * asked for first so the rule sees the exponent it really has, not the
       * sentinel. The value check is deliberately after the rewrite: x^2
       * must stay (x^2)^3 = x^6, and sqrt(x^2) must NOT become x. */
      if (b_is_num && n->a && n->a->kind == N_POW && n->a->b &&
          n->a->b->kind == N_NUM) {
        rat_t e;
        if (rat_mul(n->a->b->num, n->b->num, &e) == 0 && rat_integer(e)) {
          poly rp;
          poly_init(&rp);
          int64_t iv = 0;
          if (cst_i128_fits_i64(e.n, &iv) == 0 && iv >= -MAX_INT_EXP &&
              iv <= MAX_INT_EXP) {
            node *inner = n->a->a;
            node *rp_node;
            if (iv == 1)
              rp_node = inner;
            else if (iv > 0)
              rp_node = pow_node(m, inner, (int)iv);
            else {
              rp_node = node_new(m, N_POW);
              if (rp_node) {
                rp_node->a = inner;
                rp_node->b = num_node(m, e);
                rp_node->exp = -1;
              }
            }
            if (rp_node && poly_from_node(m, rp_node, &rp) == 0) {
              *out = rp;
              return 0;
            }
          }
        }
      }
      term *t = opaque_term(m, n); /* symbolic exponent: stays one atom */
      if (!t)
        return -1;
      poly_push(out, t);
      return 0;
    }
    if (n->exp == 0) {
      term *t = term_new(m, rat_i(cst_i128_from_i64(1)), NULL);
      if (!t)
        return -1;
      poly_push(out, t);
      return 0;
    }
    /* |g|^k folds for even k: |g|^2 is g^2 over the reals, so |g|^4 is g^4 and
     * |g|^2 * |g|^2 is g^4 too. Left as an opaque atom, d/dx ln|x| = x/|x|^2
     * could not be recognised as 1/x and check() answered UNDECIDED for a
     * correct antiderivative — the failure mode that BLOCKS correct work.
     * Odd k cannot fold (|g|^3 is not g^3) and is deliberately left alone. */
    if (n->exp > 0 && (n->exp % 2) == 0 && n->a && n->a->kind == N_FUNC &&
        n->a->fn == F_ABS && n->a->a) {
      poly g;
      if (poly_from_node(m, n->a->a, &g) == 0) {
        poly acc;
        poly_init(&acc);
        term *one = term_new(m, rat_i(cst_i128_from_i64(1)), NULL);
        if (!one)
          return -1;
        poly_push(&acc, one);
        poly cur = g;
        int e = n->exp;
        int ok = 1;
        while (e > 0 && ok) {
          if (e & 1) {
            poly r;
            if (poly_mul(m, &acc, &cur, &r) != 0)
              ok = 0;
            else
              acc = r;
          }
          e >>= 1;
          if (e && ok) {
            poly sq;
            if (poly_mul(m, &cur, &cur, &sq) != 0)
              ok = 0;
            else
              cur = sq;
          }
        }
        if (ok) {
          *out = acc;
          return 0;
        }
      }
    }
    /* (x^p)^q = x^(p*q) with p, q numeric. The positive-exponent path below
     * would otherwise take the base x^(1/3) as an opaque atom and cube it,
     * which the exponent arithmetic does get right by accident — but only for
     * a numerator that divides; (x^(1/3))^3 must collapse to x, and
     * (x^(2/3))^3 to x^2, whatever the atom bookkeeping happens to do. */
    if (n->a && n->a->kind == N_POW && n->a->b && n->a->b->kind == N_NUM) {
      rat_t e;
      if (rat_mul(n->a->b->num, rat_i(cst_i128_from_int(n->exp)), &e) == 0 &&
          rat_integer(e)) {
        int64_t iv = 0;
        if (cst_i128_fits_i64(e.n, &iv) == 0 && iv >= 0 &&
            iv <= MAX_INT_EXP) {
          if (iv == 0) {
            term *t = term_new(m, rat_i(cst_i128_from_i64(1)), NULL);
            if (!t)
              return -1;
            poly_push(out, t);
            return 0;
          }
          poly inner;
          node *rp_node = iv == 1 ? n->a->a : pow_node(m, n->a->a, (int)iv);
          if (rp_node && poly_from_node(m, rp_node, &inner) == 0) {
            *out = inner;
            return 0;
          }
        }
      }
    }
    poly base;
    if (poly_from_node(m, n->a, &base) != 0)
      return -1;
    /* constant base: fold exactly */
    if (base.n == 1 && !base.head->mono) {
      rat_t acc = rat_i(cst_i128_from_i64(1)), b0 = base.head->coef;
      int e = n->exp;
      while (e > 0) {
        if (e & 1)
          if (rat_mul(acc, b0, &acc) != 0)
            goto overflow;
        e >>= 1;
        if (e && rat_mul(b0, b0, &b0) != 0)
          goto overflow;
      }
      term *t = term_new(m, acc, NULL);
      if (!t)
        return -1;
      poly_push(out, t);
      return 0;
    }
    poly acc;
    poly_init(&acc);
    term *one = term_new(m, rat_i(cst_i128_from_i64(1)), NULL);
    if (!one)
      return -1;
    poly_push(&acc, one);
    poly cur = base;
    int e = n->exp;
    while (e > 0) {
      if (e & 1) {
        poly r;
        if (poly_mul(m, &acc, &cur, &r) != 0)
          return -1;
        acc = r;
      }
      e >>= 1;
      if (e) {
        poly sq;
        if (poly_mul(m, &cur, &cur, &sq) != 0)
          return -1;
        cur = sq;
      }
    }
    *out = acc;
    return 0;
  }
  }
  return -1;
overflow:
  snprintf(m->err, sizeof m->err, "exact coefficients overflowed in a power");
  return -1;
}

/* ---------- poly -> node ---------- */

static node *atoms_node(cst_math_t *m, atom *a) {
  /* A monomial with a negative exponent prints as a quotient, because that is
   * how a human writes it and therefore how the kernel has to spell it if
   * `1/x^2` and `x^(-2)` are ever going to compare equal. Numerator and
   * denominator are collected separately and joined once at the end. */
  node *num = NULL, *den = NULL;
  for (atom *x = a; x; x = x->next) {
    int neg = rat_neg(x->exp);
    rat_t e = neg ? (rat_t){cst_i128_neg(x->exp.n), x->exp.d} : x->exp;
    node *piece;
    if (rat_one(e))
      piece = x->base;
    else if (rat_integer(e))
      piece = pow_node(m, x->base, cst_i128_to_int(e.n));
    else if (cst_i128_eq(e.n, cst_i128_from_i64(1)) && cst_i128_eq(e.d, cst_i128_from_i64(2))) {
      /* Half power: print the radical notation the reader expects, so
       * sqrt(x^2+1) does not come back as (x^2 + 1)^(1/2). Internally they are
       * the same atom; only the spelling differs. */
      piece = func_node(m, F_SQRT, x->base);
    } else {
      /* A fractional exponent cannot be a pow_node (its exp field is an int):
       * spell it x^(p/q) so x^(3/2) prints as itself instead of as x^(1). */
      node *p = int_node(m, e.n);
      node *q = int_node(m, e.d);
      node *pw = node_new(m, N_POW);
      if (!p || !q || !pw)
        return NULL;
      pw->a = x->base;
      pw->b = bin_node(m, N_DIV, p, q);
      pw->exp = -1;
      piece = pw;
    }
    if (!piece)
      return NULL;
    if (neg) {
      den = den ? bin_node(m, N_MUL, den, piece) : piece;
      if (!den)
        return NULL;
    } else {
      num = num ? bin_node(m, N_MUL, num, piece) : piece;
      if (!num)
        return NULL;
    }
  }
  if (!den)
    return num;
  node *one = int_node(m, cst_i128_from_i64(1));
  if (!one)
    return NULL;
  return bin_node(m, N_DIV, num ? num : one, den);
}

static int term_cmp_print(const void *pa, const void *pb) {
  const term *a = *(term *const *)pa, *b = *(term *const *)pb;
  int c0 = rat_cmp(mono_degree(b->mono), mono_degree(a->mono));
  if (c0)
    return c0; /* higher degree first */
  int c = mono_cmp(a->mono, b->mono);
  if (c)
    return c;
  /* A total order, not a partial one: two terms that tie on degree and on
   * every atom must still be ordered by their coefficient, or qsort leaves
   * their relative position to the input. That is what made `u + v` print one
   * way and `v + u` another for the same function — the same expression had
   * two canonical texts, so `simplify` was not idempotent on 5.7% of a random
   * sample, and an agent that copies the printed answer got a different
   * expression than the one it asked about. */
  return rat_cmp(a->coef, b->coef);
}

static node *poly_to_node(cst_math_t *m, poly *p) {
  if (!p->n)
    return int_node(m, cst_i128_from_i64(0));
  term **arr = (term **)m_get(m, (size_t)p->n * sizeof *arr);
  if (!arr)
    return NULL;
  int i = 0;
  for (term *t = p->head; t; t = t->next)
    arr[i++] = t;
  qsort(arr, (size_t)p->n, sizeof *arr, term_cmp_print);
  node *acc = NULL;
  for (int k = 0; k < p->n; k++) {
    term *t = arr[k];
    node *body = atoms_node(m, t->mono);
    if (t->mono && !body)
      return NULL;
    int neg = rat_neg(t->coef);
    rat_t mag = rat_make(i128_abs(t->coef.n), t->coef.d);
    node *tn;
    if (!body) {
      tn = num_node(m, mag);
    } else if (rat_one(mag)) {
      tn = body;
    } else if (body->kind == N_DIV) {
      /* The coefficient belongs in the numerator: "2 * (1/x^2)" is 2/x^2, and
       * printing the product of a number and a quotient is how the same
       * expression ends up with two spellings that compare as undecided.
       *
       * A fractional coefficient splits across the division: the term
       * (1/2) * (1/x^3) is written 1/(2*x^3). Printing it 1/2/x^3 would read
       * as ((1/2)/x)^3-ish and parse back into a different tree. */
      node *num = body->a && body->a->kind == N_NUM && rat_one(body->a->num)
                      ? NULL /* the quotient's numerator was the constant 1 */
                      : body->a;
      node *den = body->b;
      if (!cst_i128_eq(mag.n, cst_i128_from_i64(1))) {
        node *c = int_node(m, mag.n);
        num = num ? bin_node(m, N_MUL, c, num) : c;
      }
      if (!num)
        num = int_node(m, cst_i128_from_i64(1));
      if (!cst_i128_eq(mag.d, cst_i128_from_i64(1))) {
        node *q = int_node(m, mag.d);
        den = den ? bin_node(m, N_MUL, q, den) : q;
      }
      tn = (num && den) ? bin_node(m, N_DIV, num, den) : NULL;
    } else {
      node *c = num_node(m, mag);
      tn = c ? bin_node(m, N_MUL, c, body) : NULL;
    }
    if (!tn)
      return NULL;
    if (neg)
      tn = un_node(m, N_NEG, tn);
    if (!tn)
      return NULL;
    acc = acc ? bin_node(m, N_ADD, acc, tn) : tn;
    if (!acc)
      return NULL;
  }
  return acc;
}

static node *canon_node(cst_math_t *m, node *n) {
  poly p;
  if (poly_from_node(m, n, &p) != 0)
    return NULL;
  if (poly_combine(m, &p) != 0)
    return NULL;
  return poly_to_node(m, &p);
}

static char *render(cst_math_t *m, node *n) {
  cst_buf_t b = {0};
  print_node(m, n, 0, &b);
  return cst_buf_steal(&b);
}

static char *render_latex(cst_math_t *m, node *n) {
  cst_buf_t b = {0};
  print_node_latex(m, n, 0, &b);
  return cst_buf_steal(&b);
}

/* Rational-function cancellation: defined with the univariate core below. */
static node *cancel_common_factor(cst_math_t *m, node *n, int var);

static char *canon_text(cst_math_t *m, node *n) {
  node *c = canon_node(m, n);
  if (!c)
    return NULL;
  return render(m, c);
}

/* ---------- differentiation ---------- */

static node *diff_node(cst_math_t *m, node *n, int var, int depth);

/* Used by the abs derivative to spell out "g != 0". The restriction needs the
 * dense polynomial type, which is defined further down with the univariate
 * core, so the whole job lives behind this declaration. */
static node *diff_abs(cst_math_t *m, node *g, node *dg, int var);

static node *diff_func(cst_math_t *m, node *n, int var, int depth) {
  node *g = n->a;
  node *dg = diff_node(m, g, var, depth + 1);
  if (!dg)
    return NULL;
  switch (n->fn) {
  case F_SIN:
    return bin_node(m, N_MUL, dg, func_node(m, F_COS, g));
  case F_COS:
    return bin_node(m, N_MUL, dg, un_node(m, N_NEG, func_node(m, F_SIN, g)));
  case F_EXP:
    return bin_node(m, N_MUL, dg, func_node(m, F_EXP, g));
  case F_LN:
    return bin_node(m, N_DIV, dg, g);
  case F_SQRT:
    return bin_node(m, N_DIV, dg,
                    bin_node(m, N_MUL, int_node(m, cst_i128_from_i64(2)), func_node(m, F_SQRT, g)));
  case F_TAN: {
    node *t = func_node(m, F_TAN, g);
    node *t2 = pow_node(m, t, 2);
    return bin_node(m, N_MUL, dg, bin_node(m, N_ADD, int_node(m, cst_i128_from_i64(1)), t2));
  }
  case F_ATAN: {
    node *g2 = pow_node(m, g, 2);
    node *den = bin_node(m, N_ADD, int_node(m, cst_i128_from_i64(1)), g2);
    return bin_node(m, N_DIV, dg, den);
  }
  case F_ASIN:
  case F_ACOS: {
    node *g2 = pow_node(m, g, 2);
    node *root = func_node(m, F_SQRT,
                           bin_node(m, N_ADD, int_node(m, cst_i128_from_i64(1)),
                                    un_node(m, N_NEG, g2)));
    node *r = bin_node(m, N_DIV, dg, root);
    return n->fn == F_ASIN ? r : un_node(m, N_NEG, r);
  }
  case F_ABS:
    /* d/dx |g| = g/|g| * g'. The body is down with the polynomial helpers,
     * because spelling out the "g != 0" restriction needs that type. */
    return diff_abs(m, g, dg, var);
  default: {
    char vn[MAX_NAME];
    snprintf(vn, sizeof vn, "%s", m->vars[var]);
    snprintf(m->err, sizeof m->err, "d/d%s of %s(..) is not implemented here",
             vn, FN_NAME[n->fn]);
    return NULL;
  }
  }
}

static node *diff_node(cst_math_t *m, node *n, int var, int depth) {
  if (depth > MAX_DEPTH) {
    snprintf(m->err, sizeof m->err, "derivative nested too deeply");
    return NULL;
  }
  switch (n->kind) {
  case N_NUM:
    return int_node(m, cst_i128_from_i64(0));
  case N_VAR:
    return int_node(m, cst_i128_from_int(n->var == var ? 1 : 0));
  case N_FUNC:
    if (n->fn == F_PI || n->fn == F_E)
      return int_node(m, cst_i128_from_i64(0));
    return diff_func(m, n, var, depth);
  case N_ADD:
    return bin_node(m, N_ADD, diff_node(m, n->a, var, depth + 1),
                    diff_node(m, n->b, var, depth + 1));
  case N_NEG:
    return un_node(m, N_NEG, diff_node(m, n->a, var, depth + 1));
  case N_MUL: {
    node *da = diff_node(m, n->a, var, depth + 1);
    node *db = diff_node(m, n->b, var, depth + 1);
    if (!da || !db)
      return NULL;
    return bin_node(m, N_ADD, bin_node(m, N_MUL, da, n->b),
                    bin_node(m, N_MUL, n->a, db));
  }
  case N_DIV: {
    node *da = diff_node(m, n->a, var, depth + 1);
    node *db = diff_node(m, n->b, var, depth + 1);
    if (!da || !db)
      return NULL;
    node *num = bin_node(m, N_ADD, bin_node(m, N_MUL, da, n->b),
                         un_node(m, N_NEG, bin_node(m, N_MUL, n->a, db)));
    return bin_node(m, N_DIV, num, pow_node(m, n->b, 2));
  }
  case N_MOD: {
    /* a mod b is a step function, not a differentiable expression: say so
     * instead of silently differentiating the remainder as if it were a
     * quotient. */
    char vn[MAX_NAME];
    snprintf(vn, sizeof vn, "%s", m->vars[var]);
    snprintf(m->err, sizeof m->err,
             "d/d%s of a remainder (a mod b) is not defined here: it is a "
             "step function", vn);
    return NULL;
  }
  case N_POW: {
    if (n->exp < 0) {
      /* A symbolic exponent — e^x, 2^x, e^(2x). d/du a^u = a^u * ln(a) * u',
       * which is real-valued only while a > 0: (-2)^x is not a real function
       * and u^v needs u > 0 as well. Rather than write a formula that holds on
       * part of the line only, the base has to be *provably* positive — e, or a
       * positive numeric constant. ln(e) folds to 1 in the canonical form, so
       * the common case prints as e^x * u'. */
      int seenb[MAX_VARS] = {0}, maxvb = 0;
      collect_vars(n->b, seenb, &maxvb);
      int seena[MAX_VARS] = {0}, maxva = 0;
      collect_vars(n->a, seena, &maxva);
      int base_has = var >= 0 && var < MAX_VARS && seena[var];
      int exp_has = var >= 0 && var < MAX_VARS && seenb[var];
      if (base_has) {
        /* The message names the variable three times, which overflows the
         * error buffer when the name is long; a short buffer keeps it exact. */
        char vn[24];
        snprintf(vn, sizeof vn, "%s", m->vars[var]);
        snprintf(m->err, sizeof m->err,
                 "d/d%s of u^v is not derived here: it needs both u > 0 and "
                 "(for a constant base) a > 0, and this kernel expresses "
                 "domains as inequalities it cannot state",
                 vn);
        return NULL;
      }
      int positive = (n->a->kind == N_FUNC && n->a->fn == F_E) ||
                     (n->a->kind == N_NUM && !cst_i128_is_neg(n->a->num.n) &&
                      !cst_i128_is_zero(n->a->num.n));
      if (!positive) {
        char vn[24];
        snprintf(vn, sizeof vn, "%s", m->vars[var]);
        snprintf(m->err, sizeof m->err,
                 "d/d%s of a^u needs a base known to be positive; only e and "
                 "positive constants qualify, and this base is neither", vn);
        return NULL;
      }
      if (!exp_has)
        return int_node(m, cst_i128_from_i64(0)); /* a^const is a constant */
      node *db = diff_node(m, n->b, var, depth + 1);
      if (!db)
        return NULL;
      node *lnbase = func_node(m, F_LN, n->a);
      if (!lnbase)
        return NULL;
      return bin_node(m, N_MUL, bin_node(m, N_MUL, n, lnbase), db);
    }
    if (n->exp == 0)
      return int_node(m, cst_i128_from_i64(0));
    node *dg = diff_node(m, n->a, var, depth + 1);
    if (!dg)
      return NULL;
    node *lower = n->exp == 1 ? int_node(m, cst_i128_from_i64(1)) : pow_node(m, n->a, n->exp - 1);
    return bin_node(m, N_MUL, bin_node(m, N_MUL, int_node(m, cst_i128_from_int(n->exp)), lower),
                    dg);
  }
  }
  return NULL;
}

/* ---------- evaluation ---------- */

typedef struct {
  int set[MAX_VARS];
  long double val[MAX_VARS];
  rat_t exact[MAX_VARS];
  int exact_ok;
  int domain;
  const char *why; /* first reason the value left its domain */
} env_t;

static long double eval_node(cst_math_t *m, node *n, env_t *e);

static long double eval_func(cst_math_t *m, node *n, env_t *e) {
  if (n->fn == F_PI)
    return (long double)M_PI;
  if (n->fn == F_E)
    return (long double)M_E;
  long double g = eval_node(m, n->a, e);
  switch (n->fn) {
  case F_SIN:
    return sinl(g);
  case F_COS:
    return cosl(g);
  case F_TAN:
    return tanl(g);
  case F_ASIN:
    if (g < -1 || g > 1) {
      e->domain = 1;
      if (!e->why) e->why = "asin outside [-1, 1]";
    }
    return asinl(g);
  case F_ACOS:
    if (g < -1 || g > 1) {
      e->domain = 1;
      if (!e->why) e->why = "acos outside [-1, 1]";
    }
    return acosl(g);
  case F_ATAN:
    return atanl(g);
  case F_SQRT:
    if (g < 0) {
      e->domain = 1;
      if (!e->why) e->why = "sqrt of a negative";
    }
    return sqrtl(g);
  case F_EXP:
    return expl(g);
  case F_LN:
    if (g <= 0) {
      e->domain = 1;
      if (!e->why) e->why = "log of a non-positive number";
    }
    return logl(g);
  case F_ABS:
    return fabsl(g);
  }
  return NAN;
}

static long double eval_node(cst_math_t *m, node *n, env_t *e) {
  switch (n->kind) {
  case N_NUM:
    return rat_ld(n->num);
  case N_VAR:
    if (!e->set[n->var]) {
      e->domain = 1;
      if (!e->why) e->why = "a free variable has no value";
      return NAN;
    }
    return e->val[n->var];
  case N_ADD:
    return eval_node(m, n->a, e) + eval_node(m, n->b, e);
  case N_NEG:
    return -eval_node(m, n->a, e);
  case N_MUL:
    return eval_node(m, n->a, e) * eval_node(m, n->b, e);
  case N_DIV: {
    long double d = eval_node(m, n->b, e);
    if (d == 0) {
      e->domain = 1;
      if (!e->why) e->why = "division by zero";
    }
    return eval_node(m, n->a, e) / d;
  }
  case N_MOD: {
    long double a = eval_node(m, n->a, e);
    long double b = eval_node(m, n->b, e);
    if (b == 0) {
      e->domain = 1;
      if (!e->why) e->why = "a remainder needs a non-zero divisor";
      return NAN;
    }
    long double r = fmodl(a, fabsl(b));
    return r < 0 ? r + fabsl(b) : r;
  }
  case N_POW: {
    long double b = eval_node(m, n->a, e);
    long double x = n->exp >= 0 ? ((long double)n->exp) : eval_node(m, n->b, e);
    if (b == 0 && x < 0) {
      e->domain = 1;
      if (!e->why) e->why = "zero to a negative power";
    }
    if (b < 0 && x != floorl(x)) {
      e->domain = 1;
      if (!e->why) e->why = "a negative base needs an integer power";
    }
    return powl(b, x);
  }
  case N_FUNC:
    return eval_func(m, n, e);
  }
  return NAN;
}

/* Replace `var` by v, recursively; used for exact substitution checks. */
static node *subst_node(cst_math_t *m, node *n, int var, rat_t v, int depth) {
  if (depth > MAX_DEPTH)
    return NULL;
  switch (n->kind) {
  case N_NUM:
  case N_VAR:
  case N_FUNC:
    if (n->kind == N_VAR && n->var == var)
      return num_node(m, v);
    if (n->kind == N_FUNC && n->fn != F_PI && n->fn != F_E) {
      node *arg = subst_node(m, n->a, var, v, depth + 1);
      return arg ? func_node(m, n->fn, arg) : NULL;
    }
    return n;
  case N_ADD:
  case N_MUL:
    return bin_node(m, n->kind,
                    subst_node(m, n->a, var, v, depth + 1),
                    subst_node(m, n->b, var, v, depth + 1));
  case N_NEG:
    return un_node(m, N_NEG, subst_node(m, n->a, var, v, depth + 1));
  case N_DIV:
    return bin_node(m, N_DIV, subst_node(m, n->a, var, v, depth + 1),
                    subst_node(m, n->b, var, v, depth + 1));
  case N_MOD:
    return bin_node(m, N_MOD, subst_node(m, n->a, var, v, depth + 1),
                    subst_node(m, n->b, var, v, depth + 1));
  case N_POW: {
    node *a = subst_node(m, n->a, var, v, depth + 1);
    if (!a)
      return NULL;
    if (n->exp >= 0)
      return pow_node(m, a, n->exp);
    node *b = subst_node(m, n->b, var, v, depth + 1);
    if (!b)
      return NULL;
    node *r = node_new(m, N_POW);
    if (!r)
      return NULL;
    r->a = a;
    r->b = b;
    r->exp = -1;
    return r;
  }
  }
  return NULL;
}

/* Exact value of n with var = v, when the canonical form collapses to a
 * single rational. Returns 1 on success. */
static int exact_value(cst_math_t *m, node *n, int var, rat_t v, rat_t *out,
                       int *had_overflow) {
  node *s = subst_node(m, n, var, v, 0);
  if (!s)
    return 0;
  poly p;
  if (poly_from_node(m, s, &p) != 0) {
    if (had_overflow)
      *had_overflow = 1;
    return 0;
  }
  if (poly_combine(m, &p) != 0) {
    if (had_overflow)
      *had_overflow = 1;
    return 0;
  }
  if (p.n == 0) { /* every term cancelled: the value is exactly 0 */
    *out = rat_i(cst_i128_from_i64(0));
    return 1;
  }
  if (p.n == 1 && !p.head->mono) {
    *out = p.head->coef;
    return 1;
  }
  return 0;
}

/* ---------- public API ---------- */

cst_math_t *cst_math_new(void) {
  cst_math_t *m = (cst_math_t *)calloc(1, sizeof *m);
  return m;
}

void cst_math_free(cst_math_t *m) {
  if (!m)
    return;
  for (size_t i = 0; i < m->narena; i++)
    free(m->arena[i]);
  free(m->arena);
  free(m);
}

const char *cst_math_error(const cst_math_t *m) {
  return m ? m->err : "no kernel";
}

const char *cst_math_conditions(const cst_math_t *m) {
  return m ? m->cond : "";
}

/* Conservative: this many significant digits is what the evaluator really
 * carries, not what LDBL_DIG advertises. */
int cst_math_digits(void) {
  int d = LDBL_DIG - 2;
  return d < 6 ? 6 : d;
}

static int resolve_var(cst_math_t *m, const char *var) {
  if (!var || !*var)
    var = "x";
  int v = var_index(m, var, strlen(var));
  if (v < 0)
    snprintf(m->err, sizeof m->err, "bad variable name '%.20s'", var);
  return v;
}

/* The best canonical form the kernel can produce for n: the expanded,
 * like-term-combined polynomial, or — when that leaves a division in place —
 * a cancelled rational function if that is shorter. One decision, used by
 * both the text and the LaTeX printers, so what you see typeset is what
 * `simplify` would have returned. NULL when neither exists; the error says
 * why.
 *
 * `var` is the variable cancellation may divide out. Every operator that
 * produces a tree (diff, integrate, cancel) must funnel its result through
 * here before printing: otherwise one operator hands back a form the next one
 * would have rewritten, and -2*x/x^4 reaches the user as the derivative of
 * 1/x^2. That is not a cosmetic problem — a chain of derivations reads back
 * the un-simplified step as if it were final. */
static node *canon_best_in(cst_math_t *m, node *n, int cv) {
  node *plain = canon_node(m, n);
  char *ptext = plain ? render(m, plain) : NULL;
  /* (x^2-1)/(x-1) has no polynomial canonical form: the quotient stays opaque
   * unless a common factor is cancelled. Only try that when the cheap path
   * left a division in place, and keep the cheap answer if cancellation is
   * refused or finds nothing — a cancelled form is not worth fabricating. */
  if (ptext && !strchr(ptext, '/')) {
    free(ptext);
    return plain;
  }
  if (!plain && m->err[0] && !strstr(m->err, "overflow")) {
    free(ptext);
    return NULL;
  }
  int v = cv;
  /* Cancelling records a domain restriction as a side effect. If the cancelled
   * form ends up not being the answer, that restriction belongs to a form we
   * are not returning, so restore the previous one. */
  char saved_cond[192];
  snprintf(saved_cond, sizeof saved_cond, "%s", m->cond);
  node *cancelled = v >= 0 ? cancel_common_factor(m, n, v) : NULL;
  node *best = plain;
  int took_cancelled = 0;
  if (cancelled) {
    node *cn = canon_node(m, cancelled);
    char *ctext = cn ? render(m, cn) : NULL;
    if (ctext && (!ptext || strlen(ctext) < strlen(ptext))) {
      best = cn;
      took_cancelled = 1;
    }
    free(ctext);
  }
  if (!took_cancelled)
    snprintf(m->cond, sizeof m->cond, "%s", saved_cond);
  free(ptext);
  if (best)
    m->err[0] = 0; /* a cancellation attempt that refused is not a failure */
  return best;
}

/* Every existing caller means "the variable x" here; diff and integrate know
 * their own variable and call the _in form directly. */
static node *canon_best(cst_math_t *m, node *n) {
  return canon_best_in(m, n, var_index(m, "x", 1));
}

char *cst_math_simplify(cst_math_t *m, const char *expr) {
  m->err[0] = 0;
  m->cond[0] = 0;
  node *n = parse_all(m, expr);
  if (!n)
    return NULL;
  node *best = canon_best(m, n);
  /* The canonical form may have cancelled a factor the input still had in a
   * denominator. The value stays on its own: the restriction travels beside it
   * through cst_math_conditions(), so it cannot be lost by a caller that only
   * wanted the expression, and cannot be mistaken for part of it. */
  return best ? render(m, best) : NULL;
}

char *cst_math_diff(cst_math_t *m, const char *expr, const char *var) {
  m->err[0] = 0;
  m->cond[0] = 0;
  node *n = parse_all(m, expr);
  if (!n)
    return NULL;
  int v = resolve_var(m, var);
  if (v < 0)
    return NULL;
  node *d = diff_node(m, n, v, 0);
  if (!d)
    return NULL;
  /* Through the same channel simplify uses, not a plain canon_node: the raw
   * quotient rule hands back -2*x/x^4 for d/dx(1/x^2), which is true and
   * useless. Funnelling here means every operator in the kernel speaks one
   * dialect, so a step quoted from `diff` can be fed straight back into
   * `equiv` without the two disagreeing about spelling. */
  node *best = canon_best_in(m, d, v);
  if (!best)
    best = d;
  char *out = render(m, best);
  if (!out && !m->err[0])
    snprintf(m->err, sizeof m->err, "derivative did not simplify");
  return out;
}

/* LaTeX for display. The canonical form is the honest thing to typeset when
 * the kernel can produce one; when it refuses (a coefficient that outgrows
 * 128 bits) the expression as parsed is still worth showing, and the header
 * says so: this is a display copy, not a claim of simplification. */
char *cst_math_to_latex(cst_math_t *m, const char *expr) {
  m->err[0] = 0;
  m->cond[0] = 0;
  node *n = parse_all(m, expr);
  if (!n)
    return NULL;
  node *c = canon_best(m, n);
  if (c)
    return render_latex(m, c);
  /* it was the canonical form that refused; the display copy does not */
  m->err[0] = 0;
  return render_latex(m, n);
}

/* "x=1.3,y=-2/3" -> env. Exact when every value is rational. */
static int parse_subs(cst_math_t *m, const char *subs, env_t *e) {
  memset(e, 0, sizeof *e);
  e->exact_ok = 1;
  if (!subs || !*subs)
    return 0;
  const char *p = subs;
  for (;;) {
    while (*p == ' ' || *p == '\t' || *p == ',' || *p == ';')
      p++;
    if (!*p)
      return 0;
    const char *eq = strchr(p, '=');
    if (!eq) {
      snprintf(m->err, sizeof m->err, "bad substitution '%.20s' (want name=value)",
               p);
      return -1;
    }
    char name[MAX_NAME];
    size_t len = (size_t)(eq - p);
    while (len && (p[len - 1] == ' ' || p[len - 1] == '\t'))
      len--;
    while (len && (*p == ' ' || *p == '\t')) {
      p++;
      len--;
    }
    if (len == 0 || len >= sizeof name) {
      snprintf(m->err, sizeof m->err, "bad substitution name");
      return -1;
    }
    memcpy(name, p, len);
    name[len] = 0;
    int v = var_index(m, name, len);
    if (v < 0) {
      snprintf(m->err, sizeof m->err, "too many variables");
      return -1;
    }
    const char *vs = eq + 1;
    while (*vs == ' ')
      vs++;
    /* exact: an integer, decimal, fraction or a small power expression */
    lex_t L;
    memset(&L, 0, sizeof L);
    L.s = vs;
    L.m = m;
    node *val = parse_expr(&L, 0);
    if (!val) {
      snprintf(m->err, sizeof m->err, "bad value for '%s'", name);
      return -1;
    }
    /* the value must be a plain number: anything left over is an error */
    const char *after = vs + L.i;
    while (*after == ' ' || *after == '\t')
      after++;
    if (*after && *after != ',' && *after != ';') {
      snprintf(m->err, sizeof m->err, "bad substitution near '%.12s'", after);
      return -1;
    }
    /* A rational substitution has to stay exact, and `1/2` is not an N_NUM:
     * the parser gives a quotient node, so the two-spelling check below used
     * to fall through to the double path and report "no exact rational value"
     * for a value that is exactly 1/2. Every grid a fuzzy-axiom check walks
     * (0, 1/10, 1/5, ...) is written that way, so the whole exact path was
     * unreachable from the one place it was most needed. Ask the canonical
     * form instead: it is exact for quotients, powers and decimal literals
     * alike, and it refuses (leaving `exact_ok` alone) when the value really
     * is not rational. */
    rat_t rv;
    int is_exact = 0;
    if (val->kind == N_NUM) {
      rv = val->num;
      is_exact = 1;
    } else if (val->kind == N_NEG && val->a && val->a->kind == N_NUM) {
      rv = val->a->num;
      rv.n = cst_i128_neg(rv.n);
      is_exact = 1;
    } else {
      poly vp;
      if (poly_from_node(m, val, &vp) == 0 && poly_combine(m, &vp) == 0 &&
          vp.n == 1 && !vp.head->mono) {
        rv = vp.head->coef;
        is_exact = 1;
      }
    }
    if (is_exact) {
      e->exact[v] = rv;
      e->val[v] = rat_ld(rv);
    } else {
      e->exact_ok = 0;
      env_t tmp;
      memset(&tmp, 0, sizeof tmp);
      e->val[v] = eval_node(m, val, &tmp);
      if (tmp.domain) {
        snprintf(m->err, sizeof m->err,
                 "substitution '%s=%s' could not be evaluated as a number",
                 name, vs);
        return -1;
      }
    }
    e->set[v] = 1;
    p = after;
  }
}

int cst_math_eval_num(cst_math_t *m, const char *expr, const char *subs,
                      long double *out) {
  m->err[0] = 0;
  m->cond[0] = 0;
  node *n = parse_all(m, expr);
  if (!n)
    return -1;
  env_t e;
  if (parse_subs(m, subs, &e) != 0)
    return -1;
  long double v = eval_node(m, n, &e);
  if (e.domain) {
    snprintf(m->err, sizeof m->err, "domain error: %s",
             e.why ? e.why : "the expression has no value there");
    return -1;
  }
  *out = v;
  return 0;
}

char *cst_math_eval_text(cst_math_t *m, const char *expr, const char *subs) {
  m->err[0] = 0;
  m->cond[0] = 0;
  node *n = parse_all(m, expr);
  if (!n)
    return NULL;
  env_t e;
  if (parse_subs(m, subs, &e) != 0)
    return NULL;
  cst_buf_t b = {0};
  /* Exact path: substitute rational values and let the canonical form decide.
   * Only the variables the expression actually uses have to be bound. */
  int exact_done = 0;
  int seen[MAX_VARS] = {0}, maxv = 0;
  collect_vars(n, seen, &maxv);
  int all_set = e.exact_ok;
  for (int i = 0; i < maxv && all_set; i++)
    if (seen[i] && !e.set[i])
      all_set = 0;
  if (all_set) {
    node *sub = n;
    for (int i = 0; i < maxv && sub; i++)
      if (seen[i])
        sub = subst_node(m, sub, i, e.exact[i], 0);
    poly p;
    if (sub && poly_from_node(m, sub, &p) == 0 && poly_combine(m, &p) == 0 &&
        p.n == 0) {
      /* everything cancelled: exactly zero, not "no exact value" */
      cst_buf_puts(&b, "exact: 0");
      exact_done = 1;
    } else if (sub && p.n == 1 && !p.head->mono) {
      char t[96];
      rat_text(p.head->coef, t, sizeof t);
      cst_buf_printf(&b, "exact: %s", t);
      if (!rat_integer(p.head->coef) || fabsl(rat_ld(p.head->coef)) > 1e15L)
        cst_buf_printf(&b, "\ndecimal: %.*Lg", cst_math_digits(),
                       rat_ld(p.head->coef));
      exact_done = 1;
    }
  }
  if (!exact_done) {
    env_t ev = e;
    long double v = eval_node(m, n, &ev);
    if (ev.domain) {
      snprintf(m->err, sizeof m->err, "no numeric value: %s",
               ev.why ? ev.why : "the expression has no value there");
      cst_buf_free(&b);
      return NULL;
    }
    /* "no exact rational value" is a claim about *this* expression, and the
     * old wording asserted a cause it had not checked: 1/3 + pi has a
     * transcendental in it, but so does 1/(x-x)... except that one has no
     * value at all. Say what is known — the kernel could not reach an exact
     * value — and leave the cause open. Calling a rational expression
     * transcendental because the substitution path bailed out was the kernel
     * blaming the arithmetic for its own gap. */
    cst_buf_printf(&b, "decimal: %.*Lg (no exact value reached: the exact "
                       "path is unavailable here, so this is a "
                       "floating-point approximation)", cst_math_digits(), v);
  }
  return cst_buf_steal(&b);
}

static void collect_vars(node *n, int *seen, int *maxv) {
  if (!n)
    return;
  if (n->kind == N_VAR && n->var >= 0 && n->var < MAX_VARS) {
    seen[n->var] = 1;
    if (n->var + 1 > *maxv)
      *maxv = n->var + 1;
  }
  collect_vars(n->a, seen, maxv);
  collect_vars(n->b, seen, maxv);
}

/* Worst scaled deviation of a-b over a fixed set of sample points. Returns
 * the deviation; *usable counts points where both sides were in a domain. */
static long double sample_diff(cst_math_t *m, node *na, node *nb, int *usable) {
  int seen[MAX_VARS] = {0}, maxv = 0;
  collect_vars(na, seen, &maxv);
  collect_vars(nb, seen, &maxv);
  int vs[MAX_VARS], nv = 0;
  for (int i = 0; i < maxv; i++)
    if (seen[i])
      vs[nv++] = i;
  long double worst = 0;
  *usable = 0;
  for (int s = 0; s < NUM_SAMPLES; s++) {
    env_t e;
    memset(&e, 0, sizeof e);
    for (int i = 0; i < nv; i++) {
      /* deterministic scatter over (-1.7, 1.7), never exactly 0 or ±1 */
      int q = (s * 37 + i * 91 + 13) % 100;
      long double x = ((long double)q) * 3.4L / 100.0L - 1.7L;
      if (fabsl(x) < 0.05L)
        x += 0.37L;
      e.val[vs[i]] = x;
      e.set[vs[i]] = 1;
    }
    long double va = eval_node(m, na, &e);
    long double vb = eval_node(m, nb, &e);
    if (e.domain || isnan((double)va) || isnan((double)vb) ||
        isinf((double)va) || isinf((double)vb))
      continue;
    (*usable)++;
    long double d = fabsl(va - vb);
    long double sc = fabsl(va) > fabsl(vb) ? fabsl(va) : fabsl(vb);
    if (sc > 1)
      d /= sc;
    if (d > worst)
      worst = d;
  }
  return worst;
}

char *cst_math_equiv_text(cst_math_t *m, const char *a, const char *b) {
  m->err[0] = 0;
  m->cond[0] = 0;
  node *na = parse_all(m, a);
  if (!na)
    return NULL;
  node *nb = parse_all(m, b);
  if (!nb)
    return NULL;
  char *sa = canon_text(m, na);
  char *sb = canon_text(m, nb);
  cst_buf_t out = {0};
  if (sa && sb && strcmp(sa, sb) == 0) {
    cst_buf_printf(&out, "IDENTICAL: both sides normalise to `%s`", sa);
    free(sa);
    free(sb);
    return cst_buf_steal(&out);
  }
  int usable = 0;
  long double worst = sample_diff(m, na, nb, &usable);
  /* The head line carries the logical status, and there are three of them, not
   * two. A sampled counterexample is a proof: the two are not the same
   * expression, full stop — that is DISAGREE. Sampling that agrees proves
   * nothing, and neither does a pair of canonical forms that differ but sample
   * the same (1/x and x^(-1) are one function in two spellings): that is
   * UNDECIDED, and calling it "not identical" was the kernel claiming a
   * verdict it had not reached. */
  if (!usable)
    cst_buf_puts(&out, "UNDECIDED: no sampled point is in both domains\n");
  else if (worst < 1e-13L)
    cst_buf_printf(&out, "UNDECIDED: agree on all %d sample points "
                         "(worst scaled gap %.2Le)\n",
                   usable, worst);
  else
    cst_buf_printf(&out, "DISAGREE: worst scaled gap %.3Le on %d sample "
                         "points\n",
                   worst, usable);
  if (sa && sb)
    cst_buf_printf(&out, "  A: %s\n  B: %s\n", sa, sb);
  else
    cst_buf_printf(&out, "  (canonical form unavailable: %s)\n",
                   m->err[0] ? m->err : "unknown reason");
  if (usable && worst < 1e-13L)
    cst_buf_puts(&out, "Sampling that agrees is necessary, not proof: these "
                       "may still differ on a set of measure zero, or off the "
                       "sampled range.");
  free(sa);
  free(sb);
  return cst_buf_steal(&out);
}

char *cst_math_check_text(cst_math_t *m, const char *f, const char *F,
                          const char *var) {
  m->err[0] = 0;
  m->cond[0] = 0;
  const char *v = (var && *var) ? var : "x";
  char *dF = cst_math_diff(m, F, v);
  cst_buf_t b = {0};
  if (!dF) {
    cst_buf_printf(&b, "CANNOT CHECK: differentiating F failed: %s",
                   m->err[0] ? m->err : "unknown reason");
    return cst_buf_steal(&b);
  }
  char *verdict = cst_math_equiv_text(m, f, dF);
  cst_buf_printf(&b, "d/d%s(F) = %s\n%s", v, dF, verdict ? verdict : "(none)");
  free(dF);
  free(verdict);
  return cst_buf_steal(&b);
}

/* ---------- univariate polynomials in one variable ---------- */

/* A dense univariate polynomial: coef[i] is the coefficient of x^i. Kept
 * separate from the sparse `poly` above because gcd and long division want
 * indexable coefficients and a well-defined degree. */
typedef struct {
  rat_t c[MAX_UPOLY_DEG + 1];
  int deg; /* -1 is the zero polynomial */
} upoly_t;

static void up_init(upoly_t *p) {
  memset(p, 0, sizeof *p);
  /* The rat_t invariant is d == 1 for zero; a memset leaves d == 0, which is
   * not a rational at all and silently poisons the first rat_add. */
  for (int i = 0; i <= MAX_UPOLY_DEG; i++)
    p->c[i].d = cst_i128_from_i64(1);
  p->deg = -1;
}

static void up_trim(upoly_t *p) {
  while (p->deg >= 0 && rat_zero(p->c[p->deg]))
    p->deg--;
}

/* Pull the coefficients of `var` out of an expanded sparse poly. Fails when
 * a term carries any other symbol (a function, another variable, 1/x). */
static int up_from_node(cst_math_t *m, node *n, int var, upoly_t *out) {
  poly p;
  up_init(out);
  if (poly_from_node(m, n, &p) != 0 || poly_combine(m, &p) != 0)
    return -1;
  for (term *t = p.head; t; t = t->next) {
    int d = 0;
    for (atom *a = t->mono; a; a = a->next) {
      if (a->base->kind == N_NUM) {
        /* a numeric atom can only appear with exponent 1 (constants fold) */
        return -1;
      }
      if (a->base->kind != N_VAR || a->base->var != var)
        return -1;
      /* This is the polynomial extractor: a fractional exponent is not a
       * polynomial term at all, so refuse instead of truncating it to an
       * integer and silently answering a different question. */
      if (!rat_integer(a->exp))
        return -1;
      d += cst_i128_to_int(a->exp.n);
    }
    if (d > MAX_UPOLY_DEG) {
      snprintf(m->err, sizeof m->err,
               "degree %d exceeds what this kernel handles (%d)", d,
               MAX_UPOLY_DEG);
      return -1;
    }
    rat_t sum;
    if (rat_add(out->c[d], t->coef, &sum) != 0) {
      snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
      return -1;
    }
    out->c[d] = sum;
    if (!rat_zero(sum) && d > out->deg)
      out->deg = d;
  }
  return 0;
}

/* out = a * b */
static int up_mul(cst_math_t *m, const upoly_t *a, const upoly_t *b,
                  upoly_t *out) {
  up_init(out);
  if (a->deg < 0 || b->deg < 0)
    return 0;
  if (a->deg + b->deg > MAX_UPOLY_DEG) {
    snprintf(m->err, sizeof m->err, "product degree exceeds %d",
             MAX_UPOLY_DEG);
    return -1;
  }
  for (int i = 0; i <= a->deg; i++) {
    if (rat_zero(a->c[i]))
      continue;
    for (int j = 0; j <= b->deg; j++) {
      if (rat_zero(b->c[j]))
        continue;
      rat_t t, sum;
      if (rat_mul(a->c[i], b->c[j], &t) != 0 ||
          rat_add(out->c[i + j], t, &sum) != 0) {
        snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
        return -1;
      }
      out->c[i + j] = sum;
    }
  }
  out->deg = a->deg + b->deg;
  up_trim(out);
  return 0;
}

/* out = a - b*scale */
static int up_sub_scaled(cst_math_t *m, upoly_t *a, const upoly_t *b,
                         rat_t scale, upoly_t *out) {
  *out = *a;
  for (int i = 0; i <= b->deg; i++) {
    rat_t t, sum;
    if (rat_mul(b->c[i], scale, &t) != 0 ||
        rat_sub(out->c[i], t, &sum) != 0) {
      snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
      return -1;
    }
    out->c[i] = sum;
  }
  up_trim(out);
  return 0;
}

/* Long division: a = q*b + r. 0 on success, -1 on overflow or a zero divisor. */
static int up_divmod(cst_math_t *m, const upoly_t *a, const upoly_t *b,
                     upoly_t *q, upoly_t *r) {
  if (b->deg < 0) {
    snprintf(m->err, sizeof m->err, "polynomial division by zero");
    return -1;
  }
  up_init(q);
  *r = *a;
  while (r->deg >= b->deg && r->deg >= 0) {
    rat_t lead;
    if (rat_div(r->c[r->deg], b->c[b->deg], &lead) != 0)
      return -1;
    int shift = r->deg - b->deg;
    if (shift > MAX_UPOLY_DEG)
      return -1;
    rat_t sum;
    if (rat_add(q->c[shift], lead, &sum) != 0)
      return -1;
    q->c[shift] = sum;
    if (shift > q->deg)
      q->deg = shift;

    upoly_t scaled;
    up_init(&scaled);
    for (int i = 0; i <= b->deg; i++) {
      rat_t t;
      if (rat_mul(b->c[i], lead, &t) != 0)
        return -1;
      scaled.c[i + shift] = t;
    }
    scaled.deg = b->deg + shift;
    up_trim(&scaled);
    upoly_t next;
    if (up_sub_scaled(m, r, &scaled, rat_i(cst_i128_from_i64(1)), &next) != 0)
      return -1;
    *r = next;
    if (r->deg >= b->deg && rat_zero(r->c[r->deg]))
      up_trim(r);
  }
  up_trim(q);
  return 0;
}

/* Monic normal form: divide through by the leading coefficient, scaled so the
 * result stays exact. Used to compare two gcds that may differ by a unit. */
static int up_monic(upoly_t *p) {
  if (p->deg < 0)
    return 0;
  rat_t lead = p->c[p->deg];
  if (rat_one(lead))
    return 0;
  for (int i = 0; i <= p->deg; i++) {
    rat_t t;
    if (rat_div(p->c[i], lead, &t) != 0)
      return -1;
    p->c[i] = t;
  }
  return 0;
}

/* gcd(a,b) over Q, monic. Returns -1 on overflow. */
static int up_gcd(cst_math_t *m, const upoly_t *a0, const upoly_t *b0,
                  upoly_t *out) {
  upoly_t a = *a0, b = *b0;
  /* Euclidean algorithm; each remainder is made monic so coefficients cannot
   * explode into a size the 128-bit rationals cannot hold. */
  int guard = 0;
  while (b.deg >= 0) {
    upoly_t q, r;
    if (up_divmod(m, &a, &b, &q, &r) != 0)
      return -1;
    if (up_monic(&r) != 0) {
      snprintf(m->err, sizeof m->err,
               "gcd intermediate coefficients overflowed exact arithmetic");
      return -1;
    }
    a = b;
    b = r;
    if (++guard > 4 * (MAX_UPOLY_DEG + 2)) {
      snprintf(m->err, sizeof m->err, "gcd did not converge");
      return -1;
    }
  }
  if (up_monic(&a) != 0) {
    snprintf(m->err, sizeof m->err,
             "gcd coefficients overflowed exact arithmetic");
    return -1;
  }
  *out = a;
  return 0;
}

static node *up_to_node(cst_math_t *m, const upoly_t *p, int var) {
  if (p->deg < 0)
    return int_node(m, cst_i128_from_i64(0));
  poly sp;
  poly_init(&sp);
  for (int i = 0; i <= p->deg; i++) {
    if (rat_zero(p->c[i]))
      continue;
    atom *a = NULL;
    if (i > 0) {
      atom *v = atom_new(m, var_node(m, var), rat_i(cst_i128_from_int(i)));
      if (!v)
        return NULL;
      a = v;
    }
    term *t = term_new(m, p->c[i], a);
    if (!t)
      return NULL;
    poly_push(&sp, t);
  }
  return poly_to_node(m, &sp);
}

/* Collect the numerator/denominator of a tree as A/B with B a non-zero
 * polynomial in var. Nested divisions are folded: (a/b)/c -> a/(b*c). */
static int up_rational(cst_math_t *m, node *n, int var, upoly_t *num,
                       upoly_t *den, int depth) {
  if (depth > MAX_DEPTH) {
    snprintf(m->err, sizeof m->err, "expression nested too deeply");
    return -1;
  }
  switch (n->kind) {
  case N_MUL: {
    /* (a/b) * (c/d) = (a*c) / (b*d). Without this branch a product falls
     * through to "expand it as one polynomial", which fails the moment either
     * factor is a quotient — so x^2/2 * 1/(x^2+1) was not recognised as a
     * single rational function at all. That is the whole reason
     * `integrate x*atan(x)` refused: by parts reaches
     * x^2/(2*(1+x^2)), and integration by parts is the only path that can
     * still see it, while partial fractions is the one that can actually
     * integrate it. Collecting the product into one numerator and one
     * denominator over polynomial arithmetic is the operation that makes the
     * tree in the AST match the algebra it stands for. */
    upoly_t an, ad, bn, bd, t;
    if (up_rational(m, n->a, var, &an, &ad, depth + 1) != 0)
      return -1;
    if (up_rational(m, n->b, var, &bn, &bd, depth + 1) != 0)
      return -1;
    if (up_mul(m, &an, &bn, num) != 0)
      return -1;
    if (up_mul(m, &ad, &bd, &t) != 0)
      return -1;
    if (t.deg < 0) {
      snprintf(m->err, sizeof m->err,
               "a factor in this product has denominator 0");
      return -1;
    }
    *den = t;
    return 0;
  }
  case N_DIV: {
    upoly_t an, ad, bn, bd, t;
    if (up_rational(m, n->a, var, &an, &ad, depth + 1) != 0)
      return -1;
    if (up_rational(m, n->b, var, &bn, &bd, depth + 1) != 0)
      return -1;
    if (bn.deg < 0) {
      snprintf(m->err, sizeof m->err,
               "the denominator cancels to exactly 0: the expression is "
               "undefined there");
      return -1;
    }
    /* (an/ad) / (bn/bd) = (an*bd) / (ad*bn) */
    if (up_mul(m, &an, &bd, num) != 0)
      return -1;
    if (up_mul(m, &ad, &bn, &t) != 0)
      return -1;
    *den = t;
    return 0;
  }
  case N_POW:
    if (n->exp < 0) {
      /* x^-3 is 1/x^3: handle via the general opaque path below */
      break;
    }
    break;
  default:
    break;
  }
  /* Everything else: expand it as one polynomial. */
  if (up_from_node(m, n, var, num) != 0)
    return -1;
  up_init(den);
  den->c[0] = rat_i(cst_i128_from_i64(1));
  den->deg = 0;
  return 0;
}

/* The excluded points of a cancelled factor g, as a domain restriction:
 * "x != 1" for the linear case, "x != 2 and x != 3" when both roots are
 * rational, and — when they are not — the factor named as a whole
 * ("x^2 - 2 != 0") rather than approximated, the same rule the quadratic
 * solver follows. */
static void cond_excluded(cst_math_t *m, const upoly_t *g, int var,
                          cst_buf_t *b) {
  const char *v = m->vars[var];
  char t[80];
  if (g->deg == 1) {
    /* a*x + b == 0  ->  x = -b/a, exactly. */
    rat_t r;
    if (rat_div(g->c[0], g->c[1], &r) != 0)
      return;
    r.n = cst_i128_neg(r.n);
    rat_text(r, t, sizeof t);
    cst_buf_printf(b, "%s != %s", v, t);
    return;
  }
  if (g->deg == 2) {
    rat_t disc, ac4, t4;
    if (rat_mul(g->c[1], g->c[1], &disc) != 0 ||
        rat_mul(g->c[2], g->c[0], &ac4) != 0 ||
        rat_mul(rat_i(cst_i128_from_i64(4)), ac4, &t4) != 0 || rat_sub(disc, t4, &disc) != 0 ||
        (cst_i128_cmp(disc.n, cst_i128_from_i64(0)) < 0) || !cst_i128_eq(disc.d, cst_i128_from_i64(1)))
      goto name_the_factor;
    i128 sq;
    if (i128_sqrt(disc.n, &sq) != 0 || !cst_i128_eq(cst_i128_mul_expr(sq, sq), disc.n))
      goto name_the_factor;
    rat_t n2a, r1, r2;
    if (rat_mul(rat_i(cst_i128_from_i64(2)), g->c[2], &n2a) != 0)
      goto name_the_factor;
    rat_t nb = g->c[1];
    nb.n = cst_i128_neg(nb.n);
    rat_t s1 = rat_make(sq, cst_i128_from_int(1));
    rat_t s2 = rat_make(cst_i128_neg(sq), cst_i128_from_i64(1)), p1, p2;
    if (rat_add(nb, s1, &p1) != 0 || rat_add(nb, s2, &p2) != 0 ||
        rat_div(p1, n2a, &r1) != 0 || rat_div(p2, n2a, &r2) != 0)
      goto name_the_factor;
    rat_text(r1, t, sizeof t);
    cst_buf_printf(b, "%s != %s", v, t);
    if (!cst_i128_eq(r1.n, r2.n) || !cst_i128_eq(r1.d, r2.d)) { /* a double root needs naming once */
      rat_text(r2, t, sizeof t);
      cst_buf_printf(b, " and %s != %s", v, t);
    }
    return;
  }
name_the_factor : {
  node *pn = up_to_node(m, g, var);
  if (!pn)
    return;
  print_node(m, pn, 0, b);
  cst_buf_puts(b, " != 0");
}
}

/* d/dx |g| = g/|g| * g', the sign of g times g'.
 *
 * This is the honest differential form the kernel can state. A piecewise
 * answer needs inequality support it does not have (the same gap that keeps
 * sqrt(x)^2 from folding to x), and a bare `sgn(x)` would be a new atom with
 * no evaluator, no derivative of its own and no printer. g/|g| is a ratio of
 * two things that already exist, and off g = 0 it *is* the sign.
 *
 * What it costs is the single point where the answer is undefined, and that is
 * published rather than dropped: at g = 0 the derivative does not exist, so
 * "g != 0" is a claim about the function, not bookkeeping. Without it a
 * derivation could quote this line and go on to treat |x| as differentiable at
 * 0. The restriction is only spelled out when g is a polynomial in var, which
 * is the case that matters; a restriction the kernel cannot express is not
 * silently omitted, it is simply not claimed. */
static node *diff_abs(cst_math_t *m, node *g, node *dg, int var) {
  node *absg = func_node(m, F_ABS, g);
  node *ratio = absg ? bin_node(m, N_DIV, g, absg) : NULL;
  if (!ratio)
    return NULL;
  upoly_t gp;
  if (up_from_node(m, g, var, &gp) == 0 && gp.deg > 0) {
    cst_buf_t cb = {0};
    cond_excluded(m, &gp, var, &cb);
    char *cond = cst_buf_steal(&cb);
    if (cond && cond[0])
      cond_note(m, cond);
    free(cond);
  }
  return bin_node(m, N_MUL, dg, ratio);
}

/* Record the hole a cancellation used up: (x^2-1)/(x-1) is x+1 only where the
 * cancelled factor x-1 was non-zero. m->cond carries that restriction to
 * cst_math_conditions(), which the printers show next to the answer. Chained
 * cancellations accumulate, so two holes are not reported as one. Overflow of
 * the fixed buffer degrades to the first restriction rather than to silence:
 * a partial "unless" is still more honest than none. */
static void record_cancel_conditions(cst_math_t *m, const upoly_t *g, int var) {
  if (g->deg <= 0)
    return;
  cst_buf_t b = {0};
  cond_excluded(m, g, var, &b);
  char *add = cst_buf_steal(&b);
  if (!add) {
    cst_buf_free(&b);
    return;
  }
  size_t used = strlen(m->cond);
  if (!add[0])
    ; /* nothing nameable: leave the record as it stands */
  else if (!used)
    snprintf(m->cond, sizeof m->cond, "%s", add);
  else if (used + 5 < sizeof m->cond)
    snprintf(m->cond + used, sizeof m->cond - used, "; %s", add);
  free(add);
}

/* Cancel the gcd of numerator and denominator. Returns NULL when there is
 * nothing to cancel, when the expression is not a rational function in var,
 * or when exact arithmetic overflowed — the caller then keeps the original
 * form, which is always a safe answer. */
static node *cancel_common_factor(cst_math_t *m, node *n, int var) {
  upoly_t num, den;
  char saved[256];
  snprintf(saved, sizeof saved, "%s", m->err);
  m->err[0] = 0;
  /* Walk the numerator/denominator split first: by the time a division reaches
   * up_from_node it has become an opaque atom and the two halves can no longer
   * be recovered. Side branches are expanded on the way down. */
  if (up_rational(m, n, var, &num, &den, 0) != 0)
    goto give_up;
  if (den.deg <= 0) { /* already a polynomial: nothing to cancel */
    goto give_up;
  }
  if (num.deg < 0) { /* 0 / B is 0 wherever B is non-zero */
    return int_node(m, cst_i128_from_i64(0));
  }
  upoly_t g, qn, qd, r;
  if (up_gcd(m, &num, &den, &g) != 0)
    goto give_up;
  if (g.deg <= 0) /* coprime: the quotient is already in lowest terms */
    goto give_up;
  if (up_divmod(m, &num, &g, &qn, &r) != 0 || r.deg >= 0)
    goto give_up;
  if (up_divmod(m, &den, &g, &qd, &r) != 0 || r.deg >= 0)
    goto give_up;
  /* Normalise the sign so the leading denominator coefficient is positive:
   * (x-1)/(-x+1) should read -1, not (x-1)/(-x+1). */
  if (qd.deg >= 0 && rat_neg(qd.c[qd.deg])) {
    for (int i = 0; i <= qd.deg; i++)
      qd.c[i].n = cst_i128_neg(qd.c[i].n);
    for (int i = 0; i <= qn.deg; i++)
      qn.c[i].n = cst_i128_neg(qn.c[i].n);
  }
  node *nn = up_to_node(m, &qn, var);
  node *dd = up_to_node(m, &qd, var);
  if (!nn || !dd)
    goto give_up;
  /* The division was only valid where the cancelled factor was non-zero, and
   * the quotient no longer says so. Record the roots of g so callers can print
   * them: dropping a hole silently is exactly the lie this kernel exists to
   * avoid. Roots are recorded exactly when g is linear (a*x+b), which is every
   * cancellation the evaluator performs on degree-1 factors; a higher-degree g
   * is named as a whole rather than factored with a guess. */
  record_cancel_conditions(m, &g, var);
  if (qd.deg == 0 && rat_one(qd.c[0]))
    return nn;
  node *out = bin_node(m, N_DIV, nn, dd);
  if (!out)
    goto give_up;
  m->err[0] = 0;
  return out;

give_up:
  snprintf(m->err, sizeof m->err, "%s", saved);
  return NULL;
}

/* Read the coefficients of var^0..var^2 out of an expanded poly. Returns the
 * degree, or -1 when some term carries another variable. */
static int poly_coeffs(node *f, int var, rat_t c[3], int *other_vars,
                       cst_math_t *m) {
  poly p;
  if (poly_from_node(m, f, &p) != 0 || poly_combine(m, &p) != 0)
    return -1;
  int deg = 0; /* an empty polynomial is the identity 0 = 0 */
  *other_vars = 0;
  for (term *t = p.head; t; t = t->next) {
    int d = 0;
    for (atom *a = t->mono; a; a = a->next) {
      int is_var = a->base->kind == N_VAR && a->base->var == var;
      int is_num = a->base->kind == N_NUM;
      if (is_var) {
        /* A fractional power of the variable is not a polynomial term; say so
         * rather than reading x^(1/2) as x^0. */
        if (!rat_integer(a->exp))
          return -1;
        d += cst_i128_to_int(a->exp.n);
      } else if (!is_num) {
        *other_vars = 1;
      }
    }
    if (*other_vars)
      return -1;
    if (d > deg)
      deg = d;
    if (d > 2)
      return d; /* caller reports "degree d": no closed form here */
    rat_t sum;
    if (rat_add(c[3 > d ? d : 0], t->coef, &sum) != 0)
      return -1;
    c[d] = sum;
  }
  return deg;
}

/* True when only even powers of the variable carry a non-zero coefficient.
 * That check is the whole safety of the y = v^2 substitution: x^4 - 5x^2 + 4
 * has it, x^4 - 5x + 4 does not and must not be touched. */
static int up_even_only(const upoly_t *p) {
  for (int i = 1; i <= p->deg; i += 2)
    if (!rat_zero(p->c[i]))
      return 0;
  return 1;
}

/* One real root of the biquadratic: either the rational r, or sign*sqrt(y).
 * The two spellings are kept apart instead of being flattened to a decimal,
 * because sqrt(3) is an answer and 1.7320508 is not. */
typedef struct {
  rat_t r;  /* the value, when surd == 0 */
  rat_t y;  /* the radicand, when surd != 0 */
  int sign;
  int surd;
} bq_root;

/* Display order only — never a value, never a verdict. Roots of the same
 * equation can only be compared by their approximation anyway (2 against
 * sqrt(3)), so the text is sorted on long doubles and nothing else depends on
 * it. */
static long double bq_value(const bq_root *r) {
  if (!r->surd)
    return rat_ld(r->r);
  return ((long double)r->sign) * sqrtl(rat_ld(r->y));
}

static void bq_sort(bq_root *r, int n) {
  for (int i = 0; i < n; i++)
    for (int j = i + 1; j < n; j++)
      if (bq_value(&r[j]) < bq_value(&r[i])) {
        bq_root t = r[i];
        r[i] = r[j];
        r[j] = t;
      }
}

/* cst_math_solve_text's biquadratic path: an even-degree polynomial carrying
 * only even powers is a quadratic in y = v^2, so it is solvable exactly
 * without Cardano. Each y root is driven back through v = +/-sqrt(y):
 *   - a perfect square y gives two rational roots, checked by substitution;
 *   - a non-square positive y gives v = +/-sqrt(y), an exact surd;
 *   - a negative y has no real v, and that branch is named as empty rather
 *     than swallowed — swallowing it made x^4 = 16 refuse to answer at all,
 *     because the y = -4 branch took the x = +/-2 branch down with it.
 * Returns NULL when the equation is not of this shape or when a y root is not
 * exactly nameable (an irrational y would need a nested radical); *why then
 * says which, so the caller's refusal can distinguish "wrong shape, never
 * tried" from "right shape, out of reach" — a reader cannot tell those apart
 * otherwise, and the difference is the whole claim. */
static char *solve_biquadratic(cst_math_t *m, node *f, int var,
                               const char *vname, const char **why) {
  *why = NULL;
  upoly_t p;
  if (up_from_node(m, f, var, &p) != 0)
    return NULL;
  if (p.deg < 4 || p.deg % 2 != 0)
    return NULL; /* odd degree cannot be even-only */
  if (!up_even_only(&p))
    return NULL;
  /* Build the polynomial in y = v^2: y^k has coefficient p.c[2k]. */
  upoly_t q;
  up_init(&q);
  for (int k = 0; 2 * k <= p.deg && k <= MAX_UPOLY_DEG; k++)
    q.c[k] = p.c[2 * k];
  q.deg = p.deg / 2;
  up_trim(&q);
  if (q.deg != 2) {
    /* p.deg >= 4, so q.deg >= 2: anything else means degree 6 or more, which
     * gives a cubic (or worse) in y and needs Cardano. */
    *why = "only even powers appear, but the substituted equation in y is "
           "cubic or worse";
    return NULL;
  }
  rat_t a = q.c[2], bq = q.c[1], c0 = q.c[0];
  rat_t b2, four_ac, disc;
  if (rat_mul(bq, bq, &b2) != 0 || rat_mul(a, c0, &four_ac) != 0 ||
      rat_mul(four_ac, rat_i(cst_i128_from_i64(4)), &four_ac) != 0 ||
      rat_sub(b2, four_ac, &disc) != 0)
    return NULL;
  cst_buf_t out = {0};
  /* A negative discriminant in y means the y-equation has no real root at
   * all, so neither does f. That is an answer, not a refusal. */
  if ((cst_i128_cmp(disc.n, cst_i128_from_i64(0)) < 0)) {
    char dt[96];
    rat_text(disc, dt, sizeof dt);
    cst_buf_printf(&out,
                   "no real solution: with y = %s^2 the equation becomes a "
                   "quadratic in y whose discriminant b^2-4ac = %s is negative",
                   vname, dt);
    return cst_buf_steal(&out);
  }
  rat_t yroot[2];
  int ny = 0;
  if (rat_zero(disc)) {
    rat_t two_a, nb = bq;
    nb.n = cst_i128_neg(nb.n);
    if (rat_mul(rat_i(cst_i128_from_i64(2)), a, &two_a) != 0 ||
        rat_div(nb, two_a, &yroot[0]) != 0)
      return NULL;
    ny = 1; /* a double root in y still gives two v values */
  } else {
    /* A rational y root needs the discriminant to be a perfect square of an
     * integer; a non-square one would put a nested radical (sqrt of sqrt)
     * into the answer, so it is refused instead of approximated. */
    i128 sq = cst_i128_from_i64(0);
    if (!cst_i128_eq(disc.d, cst_i128_from_i64(1)) || i128_sqrt(disc.n, &sq) != 0 || !cst_i128_eq(cst_i128_mul_expr(sq, sq), disc.n)) {
      /* An irrational y means v = sqrt((b +/- sqrt(D)) / 2a): a nested
       * radical. That is a real closed form, and this kernel does not have
       * one, so it says so rather than printing a decimal. */
      *why = "the y-equation's discriminant is not a perfect square, so the "
             "roots would need nested radicals";
      return NULL;
    }
    rat_t two_a, nb = bq, p1, p2;
    rat_t s1 = rat_make(sq, cst_i128_from_int(1));
    rat_t s2 = rat_make(cst_i128_neg(sq), cst_i128_from_i64(1));
    nb.n = cst_i128_neg(nb.n);
    if (rat_mul(rat_i(cst_i128_from_i64(2)), a, &two_a) != 0 ||
        rat_add(nb, s1, &p1) != 0 || rat_add(nb, s2, &p2) != 0 ||
        rat_div(p1, two_a, &yroot[0]) != 0 ||
        rat_div(p2, two_a, &yroot[1]) != 0)
      return NULL;
    ny = 2;
  }
  bq_root roots[4];
  int n = 0;
  rat_t no_real[2];
  int nnr = 0;
  for (int i = 0; i < ny; i++) {
    rat_t y = yroot[i];
    if (rat_zero(y)) {
      roots[n].r = rat_i(cst_i128_from_i64(0));
      roots[n].sign = 1;
      roots[n].surd = 0;
      n++;
      continue;
    }
    if ((cst_i128_cmp(y.n, cst_i128_from_i64(0)) < 0)) { /* this kernel is real-only: no complex pair is invented */
      no_real[nnr++] = y;
      continue;
    }
    i128 sn = cst_i128_from_i64(0), sd = cst_i128_from_i64(0);
    if (i128_sqrt(y.n, &sn) == 0 && cst_i128_eq(cst_i128_mul_expr(sn, sn), y.n) && i128_sqrt(y.d, &sd) == 0 &&
        cst_i128_eq(cst_i128_mul_expr(sd, sd), y.d)) {
      rat_t r, rn;
      rat_norm(&r, sn, sd);
      rn = r;
      rn.n = cst_i128_neg(rn.n);
      roots[n].r = rn;
      roots[n].sign = 1;
      roots[n].surd = 0;
      n++;
      roots[n].r = r;
      roots[n].sign = 1;
      roots[n].surd = 0;
      n++;
    } else {
      roots[n].y = y;
      roots[n].sign = -1;
      roots[n].surd = 1;
      n++;
      roots[n].y = y;
      roots[n].sign = 1;
      roots[n].surd = 1;
      n++;
    }
  }
  if (!n) {
    /* every branch had y < 0, so every branch is empty: again an answer */
    cst_buf_printf(&out, "no real solution: %s^2 = ", vname);
    for (int i = 0; i < nnr; i++) {
      char yt[96];
      rat_text(no_real[i], yt, sizeof yt);
      cst_buf_printf(&out, "%s%s", i ? " and " : "", yt);
    }
    cst_buf_printf(&out,
                   nnr > 1 ? " are negative, and a square is never negative"
                           : " is negative, and a square is never negative");
    return cst_buf_steal(&out);
  }
  /* Verify before printing. A rational root substitutes into f and must give
   * exactly 0. A surd root cannot be substituted as a rational, but f(sqrt(y))
   * *is* a*y^2 + b*y + c0 because y = v^2 by definition — so checking that
   * identity exactly is the substitution, not a shortcut around it. */
  int surds = 0;
  for (int i = 0; i < n; i++) {
    if (!roots[i].surd) {
      rat_t back;
      int ovf = 0;
      if (!exact_value(m, f, var, roots[i].r, &back, &ovf) ||
          !rat_zero(back)) {
        cst_buf_free(&out);
        return NULL; /* a root that does not substitute back is not a root */
      }
      continue;
    }
    surds = 1;
    rat_t y2, t1, t2, sum;
    if (rat_mul(roots[i].y, roots[i].y, &y2) != 0 ||
        rat_mul(a, y2, &t1) != 0 || rat_mul(bq, roots[i].y, &t2) != 0 ||
        rat_add(t1, t2, &sum) != 0 || rat_add(sum, c0, &sum) != 0 ||
        !rat_zero(sum)) {
      cst_buf_free(&out);
      return NULL;
    }
  }
  bq_sort(roots, n);
  cst_buf_printf(&out, "%s = ", vname);
  for (int i = 0; i < n; i++) {
    if (i)
      cst_buf_puts(&out, " or ");
    char t[96];
    if (!roots[i].surd) {
      rat_text(roots[i].r, t, sizeof t);
      cst_buf_printf(&out, "%s", t);
    } else {
      rat_text(roots[i].y, t, sizeof t);
      cst_buf_printf(&out, "%ssqrt(%s)", roots[i].sign < 0 ? "-" : "", t);
    }
  }
  cst_buf_printf(&out, " (exact, biquadratic: y = %s^2)", vname);
  if (surds)
    cst_buf_printf(&out,
                   "\ncheck: each rational root substitutes to exactly 0, and "
                   "each sqrt root squares to an exact root of the "
                   "y-equation");
  else
    cst_buf_printf(&out, "\ncheck: every root substitutes to exactly 0");
  if (nnr) {
    cst_buf_printf(&out, "\nnote: the substitution also asks for %s^2 = ", vname);
    for (int i = 0; i < nnr; i++) {
      char yt[96];
      rat_text(no_real[i], yt, sizeof yt);
      cst_buf_printf(&out, "%s%s", i ? " and " : "", yt);
    }
    cst_buf_printf(&out,
                   ", which no real %s satisfies: that branch adds no root "
                   "(the complex pair is not reported)",
                   vname);
  }
  return cst_buf_steal(&out);
}

#include "math_kernel_extra.inc"

char *cst_math_solve_text(cst_math_t *m, const char *eq, const char *var) {
  m->err[0] = 0;
  m->cond[0] = 0;
  const char *v = (var && *var) ? var : "x";
  const char *sign = strchr(eq, '=');
  node *lhs, *rhs;
  if (sign) {
    size_t n = (size_t)(sign - eq);
    char *left = (char *)malloc(n + 1);
    if (!left)
      return NULL;
    memcpy(left, eq, n);
    left[n] = 0;
    lhs = parse_all(m, left);
    free(left);
    if (!lhs)
      return NULL;
    rhs = parse_all(m, sign + 1);
    if (!rhs)
      return NULL;
  } else {
    lhs = parse_all(m, eq);
    if (!lhs)
      return NULL;
    rhs = int_node(m, cst_i128_from_i64(0));
  }
  int vi = resolve_var(m, v);
  if (vi < 0)
    return NULL;
  node *f = bin_node(m, N_ADD, lhs, un_node(m, N_NEG, rhs));
  if (!f)
    return NULL;
  /* opaque atoms (sin(x), 1/x, e^x) are not a polynomial in v: refuse */
  {
    poly probe;
    if (poly_from_node(m, f, &probe) != 0)
      return NULL;
    for (term *t = probe.head; t; t = t->next)
      for (atom *a = t->mono; a; a = a->next) {
        if (a->base->kind == N_FUNC || a->base->kind == N_DIV ||
            (a->base->kind == N_POW && a->base->exp < 0)) {
          int uses_v = 0;
          int seen[MAX_VARS] = {0}, maxv = 0;
          collect_vars(a->base, seen, &maxv);
          uses_v = seen[vi];
          if (uses_v) {
            cst_buf_t b = {0};
            cst_buf_printf(&b,
                           "non-polynomial in %s: `%s` cannot be cleared. "
                           "Not attempted — solve it numerically or by hand.",
                           v, a->key);
            return cst_buf_steal(&b);
          }
        }
      }
  }
  rat_t c[3] = {{cst_i128_from_i64(0), cst_i128_from_i64(1)}, {cst_i128_from_i64(0), cst_i128_from_i64(1)}, {cst_i128_from_i64(0), cst_i128_from_i64(1)}};
  int other = 0;
  int deg = poly_coeffs(f, vi, c, &other, m);
  cst_buf_t b = {0};
  if (deg < 0) {
    cst_buf_printf(&b, "cannot solve: the equation is not a polynomial in %s "
                       "(other symbols or a non-polynomial term remain)", v);
    return cst_buf_steal(&b);
  }
  if (deg == 3) {
    upoly_t cubic;
    if (up_from_node(m, f, vi, &cubic) != 0) {
      cst_buf_free(&b);
      return NULL;
    }
    cst_buf_free(&b);
    return solve_cubic(m, &cubic, vi);
  }
  if (deg > 3) {
    /* A biquadratic is a quadratic in disguise: x^4 - 5x^2 + 4 = 0 is
     * y^2 - 5y + 4 = 0 with y = x^2, and the existing exact solver already
     * handles that. Refusing it as "degree 4" was a false limit — the worst
     * kind, because a correct refusal and an unnecessary one look the same to
     * whatever is reading the answer. */
    const char *why = NULL;
    char *bq = solve_biquadratic(m, f, vi, v, &why);
    if (bq)
      return bq;
    if (why)
      cst_buf_printf(&b, "degree %d in %s: %s. The kernel solves degree 1-2 "
                         "exactly, degree 3 when it factors over the "
                         "rationals, and degree 4 when only even powers "
                         "appear and the substituted quadratic has rational "
                         "roots. Not attempted.",
                     deg, v, why);
    else
      cst_buf_printf(&b, "degree %d in %s: no closed form in this kernel "
                         "(it solves degree 1-2 exactly, degree 3 when it "
                         "factors over the rationals, and degree 4 when only "
                         "even powers appear). Not attempted.",
                     deg, v);
    return cst_buf_steal(&b);
  }
  if (deg <= 0) {
    if (rat_zero(c[0]))
      cst_buf_printf(&b, "IDENTITY: every %s satisfies it", v);
    else
      cst_buf_printf(&b, "NO SOLUTION: it reduces to the false statement "
                         "c = 0 with c != 0");
    return cst_buf_steal(&b);
  }
  if (deg == 1) {
    if (rat_zero(c[1])) {
      cst_buf_printf(&b, "NO SOLUTION: the %s coefficient is 0 but the "
                         "constant is not", v);
      return cst_buf_steal(&b);
    }
    rat_t x;
    if (rat_div(c[0], c[1], &x) != 0 || rat_mul(x, rat_i(cst_i128_from_i64(-1)), &x) != 0) {
      cst_buf_printf(&b, "coefficient overflow; not solved");
      return cst_buf_steal(&b);
    }
    char t[96];
    rat_text(x, t, sizeof t);
    cst_buf_printf(&b, "%s = %s (exact, linear)", v, t);
    if (!rat_integer(x))
      cst_buf_printf(&b, "\n%s = %.*Lg", v, cst_math_digits(), rat_ld(x));
    rat_t back;
    int ovf = 0;
    if (exact_value(m, f, vi, x, &back, &ovf) && rat_zero(back))
      cst_buf_printf(&b, "\ncheck: substituting back gives exactly 0");
    else if (ovf)
      cst_buf_printf(&b, "\ncheck: substitution overflowed exact arithmetic — "
                         "verify numerically");
    return cst_buf_steal(&b);
  }
  /* quadratic: a v^2 + b v + c0 = 0 */
  rat_t a = c[2], bq = c[1], c0 = c[0];
  rat_t b2, four_ac, disc;
  if (rat_mul(bq, bq, &b2) != 0 || rat_mul(a, c0, &four_ac) != 0 ||
      rat_mul(four_ac, rat_i(cst_i128_from_i64(4)), &four_ac) != 0 ||
      rat_sub(b2, four_ac, &disc) != 0) {
    cst_buf_printf(&b, "quadratic coefficients overflow exact arithmetic; "
                       "not solved here");
    return cst_buf_steal(&b);
  }
  if (rat_neg(disc)) {
    char dt[64];
    rat_text(disc, dt, sizeof dt);
    cst_buf_printf(&b, "no real solution: the discriminant %s is negative",
                   dt);
    return cst_buf_steal(&b);
  }
  i128 sn = cst_i128_from_i64(0), sd = cst_i128_from_i64(0);
  int perfect = !rat_neg(disc) && i128_sqrt(disc.n, &sn) == 0 &&
                i128_sqrt(disc.d, &sd) == 0 && cst_i128_eq(cst_i128_mul_expr(sn, sn), disc.n) &&
                cst_i128_eq(cst_i128_mul_expr(sd, sd), disc.d);
  rat_t two_a;
  if (rat_mul(a, rat_i(cst_i128_from_i64(2)), &two_a) != 0) {
    cst_buf_printf(&b, "coefficient overflow; not solved");
    return cst_buf_steal(&b);
  }
  if (perfect) {
    rat_t sq;
    rat_norm(&sq, sn, sd);
    rat_t r1, r2;
    if (rat_add(rat_i(cst_i128_from_i64(-1)), rat_i(cst_i128_from_i64(0)), &r1) != 0 || rat_div(bq, two_a, &r1) != 0 ||
        rat_div(sq, two_a, &r2) != 0) {
      cst_buf_printf(&b, "coefficient overflow; not solved");
      return cst_buf_steal(&b);
    }
    /* roots are -b/(2a) ± sq/(2a) */
    rat_t mid;
    if (rat_mul(r1, rat_i(cst_i128_from_i64(-1)), &mid) != 0) {
      cst_buf_printf(&b, "coefficient overflow; not solved");
      return cst_buf_steal(&b);
    }
    rat_t x1, x2;
    if (rat_add(mid, r2, &x1) != 0 || rat_sub(mid, r2, &x2) != 0) {
      cst_buf_printf(&b, "coefficient overflow; not solved");
      return cst_buf_steal(&b);
    }
    char t1[96], t2[96];
    rat_text(x1, t1, sizeof t1);
    rat_text(x2, t2, sizeof t2);
    if (rat_zero(disc))
      cst_buf_printf(&b, "%s = %s (exact, double root: discriminant 0)", v, t1);
    else
      cst_buf_printf(&b, "%s = %s or %s = %s (exact, quadratic)", v, t1, v, t2);
    rat_t v1, v2;
    int o1 = 0, o2 = 0;
    int k1 = exact_value(m, f, vi, x1, &v1, &o1);
    int k2 = exact_value(m, f, vi, x2, &v2, &o2);
    if (k1 && k2 && rat_zero(v1) && rat_zero(v2))
      cst_buf_printf(&b, "\ncheck: both roots substitute to exactly 0");
    return cst_buf_steal(&b);
  }
  /* irrational roots: give the exact surd form plus decimals */
  char bs[96], acs[96], ds[96];
  rat_text(bq, bs, sizeof bs);
  rat_text(four_ac, acs, sizeof acs);
  rat_text(disc, ds, sizeof ds);
  char tas[96];
  rat_text(two_a, tas, sizeof tas);
  cst_buf_printf(&b,
                 "%s = (-(%s) ± sqrt(%s)) / (%s)   [b^2-4ac = %s, not a "
                 "perfect square]\n",
                 v, bs, ds, tas, ds);
  long double dd = sqrtl(rat_ld(disc));
  long double lb = rat_ld(bq), la = rat_ld(a);
  if (la != 0) {
    cst_buf_printf(&b, "%s = %.*Lg or %.*Lg", v, cst_math_digits(),
                   (-lb + dd) / (2 * la), cst_math_digits(),
                   (-lb - dd) / (2 * la));
    cst_buf_printf(&b, "\ncheck: substitute numerically; the decimals are not "
                       "exact");
  }
  return cst_buf_steal(&b);
}

#include "math_present.inc"
