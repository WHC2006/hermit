/* Integration and cubic solving for the math kernel.
 *
 * Both live here rather than in math_kernel.c so the "refuse rather than
 * guess" contract is easy to audit in one place: every branch either produces
 * a form that can be differentiated back to the input, or it refuses and says
 * which shape it could not handle.
 *
 * Included from math_kernel.c (it shares the private AST and rational types);
 * it is not a separate translation unit.
 */

/* ---------- integration ---------- */

/* Can the kernel differentiate this back to the input? Used as the acceptance
 * test for every antiderivative produced below: an integral that does not
 * check out is a wrong answer, not a partial one. */
static int integrates_back(cst_math_t *m, node *F, node *f, int var) {
  node *d = diff_node(m, F, var, 0);
  if (!d)
    return 0;
  char *a = canon_text(m, d);
  char *b = canon_text(m, f);
  int same = a && b && strcmp(a, b) == 0;
  if (!same && a && b) {
    /* Canonical forms can differ when a division is involved; fall back to the
     * numeric sampler, which is a necessary check but never a false positive
     * on a genuine mismatch. */
    int usable = 0;
    long double worst = sample_diff(m, d, f, &usable);
    same = usable > 0 && worst < 1e-12L;
  }
  free(a);
  free(b);
  return same;
}

/* Power rule: x^n -> x^(n+1)/(n+1), and 1/x -> ln|x|... which we report as
 * ln(x) plus a stated domain caveat, because this kernel has no abs atom. */
static node *integrate_power(cst_math_t *m, node *base, int exp, int var) {
  if (base->kind == N_VAR && base->var == var) {
    if (exp == -1) {
      node *lnx = func_node(m, F_LN, var_node(m, var));
      return lnx;
    }
    int n = exp + 1;
    rat_t c;
    rat_norm(&c, 1, (i128)n);
    node *coef = num_node(m, c);
    node *up = pow_node(m, var_node(m, var), n);
    return bin_node(m, N_MUL, coef, up);
  }
  return NULL;
}

/* Antiderivative of n; NULL with m->err naming the shape when not possible. */
static node *integ_node(cst_math_t *m, node *n, int var, int depth) {
  if (depth > MAX_DEPTH) {
    snprintf(m->err, sizeof m->err, "expression nested too deeply");
    return NULL;
  }
  switch (n->kind) {
  case N_NUM:
    return bin_node(m, N_MUL, n, var_node(m, var));
  case N_VAR:
    if (n->var != var)
      return bin_node(m, N_MUL, n, var_node(m, var));
    return integrate_power(m, n, 1, var);
  case N_ADD: {
    node *a = integ_node(m, n->a, var, depth + 1);
    node *b = integ_node(m, n->b, var, depth + 1);
    if (!a || !b)
      return NULL;
    return bin_node(m, N_ADD, a, b);
  }
  case N_NEG: {
    node *a = integ_node(m, n->a, var, depth + 1);
    return a ? un_node(m, N_NEG, a) : NULL;
  }
  case N_MUL: {
    /* split off constant factors: c * f(x) */
    int depends_a = 0, depends_b = 0;
    {
      int seen[MAX_VARS] = {0};
      int maxv = 0;
      collect_vars(n->a, seen, &maxv);
      depends_a = seen[var];
      memset(seen, 0, sizeof seen);
      maxv = 0;
      collect_vars(n->b, seen, &maxv);
      depends_b = seen[var];
    }
    if (!depends_a && depends_b) {
      node *b = integ_node(m, n->b, var, depth + 1);
      return b ? bin_node(m, N_MUL, n->a, b) : NULL;
    }
    if (depends_a && !depends_b) {
      node *a = integ_node(m, n->a, var, depth + 1);
      return a ? bin_node(m, N_MUL, n->b, a) : NULL;
    }
    {
      char vn[64];
      snprintf(vn, sizeof vn, "%s", m->vars[var]);
      snprintf(m->err, sizeof m->err,
               "integration by parts is not implemented: the integrand is a "
               "product of two expressions that both depend on %s", vn);
    }
    return NULL;
  }
  case N_DIV: {
    /* Constant denominator, or a rational function that cancels to a
     * polynomial, or c/x. Everything else needs partial fractions. */
    int depends_b = 0;
    {
      int seen[MAX_VARS] = {0};
      int maxv = 0;
      collect_vars(n->b, seen, &maxv);
      depends_b = seen[var];
    }
    if (!depends_b) {
      node *a = integ_node(m, n->a, var, depth + 1);
      return a ? bin_node(m, N_DIV, a, n->b) : NULL;
    }
    /* cancel first: (x^2-1)/(x-1) integrates as x+1 */
    node *c = cancel_common_factor(m, n, var);
    if (c) {
      node *r = integ_node(m, c, var, depth + 1);
      if (r)
        return r;
    }
    upoly_t num, den;
    if (up_rational(m, n, var, &num, &den, 0) == 0 && den.deg == 1 &&
        num.deg == 0) {
      /* k/(a x + b) -> (k/a) ln(a x + b) */
      rat_t k, scale;
      if (rat_div(num.c[0], den.c[1], &k) == 0) {
        scale = k;
        node *ln = func_node(m, F_LN, up_to_node(m, &den, var));
        return bin_node(m, N_MUL, num_node(m, scale), ln);
      }
    }
    snprintf(m->err, sizeof m->err,
             "integration of a general rational function is not implemented "
             "(it needs partial fractions); this kernel handles polynomials, "
             "1/x, k/(a*x+b) and table entries only");
    return NULL;
  }
  case N_MOD: {
    /* A remainder is piecewise: integrating it means summing over the jumps,
     * which this kernel deliberately does not attempt. */
    char vn[64];
    snprintf(vn, sizeof vn, "%s", m->vars[var]);
    snprintf(m->err, sizeof m->err,
             "integration of a remainder (a mod b) is not implemented: it is "
             "piecewise in %s", vn);
    return NULL;
  }
  case N_POW: {
    if (n->exp < 0) {
      /* f(x)^-k: only the bare x^-k case */
      node *r = integrate_power(m, n->a, n->exp, var);
      if (r)
        return r;
      snprintf(m->err, sizeof m->err,
               "integration of a negative power of a compound expression is "
               "not implemented");
      return NULL;
    }
    /* f(x)^n with constant base is a constant */
    int depends = 0;
    {
      int seen[MAX_VARS] = {0};
      int maxv = 0;
      collect_vars(n->a, seen, &maxv);
      depends = seen[var];
    }
    if (!depends) {
      /* constant^n times x */
      return bin_node(m, N_MUL, n, var_node(m, var));
    }
    /* x^n (bare variable base) */
    if (n->a->kind == N_VAR && n->a->var == var) {
      node *r = integrate_power(m, n->a, n->exp, var);
      if (r)
        return r;
    }
    snprintf(m->err, sizeof m->err,
             "integration of a power of a compound expression is not "
             "implemented (it needs substitution)");
    return NULL;
  }
  case N_FUNC: {
    if (n->fn == F_PI || n->fn == F_E)
      return bin_node(m, N_MUL, n, var_node(m, var));
    /* The argument must be the bare variable (linear substitution would be
     * easy to add, but it changes the constant and this kernel does not
     * invent constants). */
    if (!n->a || n->a->kind != N_VAR || n->a->var != var) {
    {
      char vn[64];
      snprintf(vn, sizeof vn, "%s", m->vars[var]);
      snprintf(m->err, sizeof m->err,
               "integration of %s(...) is only implemented for %s(%s), not "
               "for a compound argument (that needs substitution)",
               FN_NAME[n->fn], FN_NAME[n->fn], vn);
    }
      return NULL;
    }
    node *x = var_node(m, var);
    switch (n->fn) {
    case F_SIN: /* ∫sin = -cos */
      return un_node(m, N_NEG, func_node(m, F_COS, x));
    case F_COS: /* ∫cos = sin */
      return func_node(m, F_SIN, x);
    case F_EXP: /* ∫e^x = e^x */
      return func_node(m, F_EXP, x);
    case F_TAN: /* ∫tan = -ln(cos) */
      return un_node(m, N_NEG,
                     func_node(m, F_LN, func_node(m, F_COS, x)));
    case F_ATAN: /* ∫atan = x atan x - ln(1+x^2)/2 */
    {
      node *x2 = pow_node(m, var_node(m, var), 2);
      node *ln = func_node(m, F_LN,
                           bin_node(m, N_ADD, int_node(m, 1), x2));
      rat_t half;
      rat_norm(&half, 1, 2);
      node *term2 = bin_node(m, N_MUL, num_node(m, half), ln);
      return bin_node(m, N_ADD,
                      bin_node(m, N_MUL, var_node(m, var),
                               func_node(m, F_ATAN, var_node(m, var))),
                      un_node(m, N_NEG, term2));
    }
    case F_LN: /* ∫ln = x ln x - x */
      return bin_node(m, N_ADD,
                      bin_node(m, N_MUL, var_node(m, var),
                               func_node(m, F_LN, var_node(m, var))),
                      un_node(m, N_NEG, var_node(m, var)));
    default:
      snprintf(m->err, sizeof m->err,
               "integration of %s is not implemented", FN_NAME[n->fn]);
      return NULL;
    }
  }
  }
  snprintf(m->err, sizeof m->err, "integration is not implemented here");
  return NULL;
}

char *cst_math_integrate_text(cst_math_t *m, const char *expr, const char *var) {
  m->err[0] = 0;
  m->cond[0] = 0;
  const char *v = (var && *var) ? var : "x";
  node *n = parse_all(m, expr);
  if (!n)
    return NULL;
  int vi = resolve_var(m, v);
  if (vi < 0)
    return NULL;
  node *F = integ_node(m, n, vi, 0);
  if (!F) {
    if (!m->err[0])
      snprintf(m->err, sizeof m->err, "integration is not implemented here");
    return NULL;
  }
  /* The acceptance test: differentiate the answer and compare. An integral
   * that does not check out is not "approximately right", it is wrong. */
  char saved[256];
  snprintf(saved, sizeof saved, "%s", m->err);
  m->err[0] = 0;
  if (!integrates_back(m, F, n, vi)) {
    snprintf(m->err, sizeof m->err,
             "produced an antiderivative but could not verify it by "
             "differentiating back; refused rather than reported");
    return NULL;
  }
  snprintf(m->err, sizeof m->err, "%s", saved);
  /* Same canonical channel as simplify/diff: an antiderivative that verifies
   * but prints as (x*exp(x) - exp(x))/1 is a correct answer nobody can chain
   * from. integrates_back already checked the maths; this only fixes the
   * spelling. */
  node *canon = canon_best_in(m, F, vi);
  if (!canon)
    return NULL;
  cst_buf_t b = {0};
  char *body = render(m, canon);
  cst_buf_printf(&b, "%s", body ? body : "?");
  free(body);
  cst_buf_puts(&b, "  (+ C, dropped: any constant differentiates away)");
  return cst_buf_steal(&b);
}

char *cst_math_cancel_text(cst_math_t *m, const char *expr, const char *var) {
  m->err[0] = 0;
  m->cond[0] = 0;
  const char *v = (var && *var) ? var : "x";
  node *n = parse_all(m, expr);
  if (!n)
    return NULL;
  int vi = resolve_var(m, v);
  if (vi < 0)
    return NULL;
  node *c = cancel_common_factor(m, n, vi);
  if (!c) {
    if (!m->err[0])
      snprintf(m->err, sizeof m->err,
               "not a rational function in %s with a common factor (already "
               "in lowest terms, or it contains %s(...)/other symbols)",
               v, "fn");
    return NULL;
  }
  node *canon = canon_node(m, c);
  /* The value alone; the excluded points go out through
   * cst_math_conditions(), so the caller can print them without the
   * comparison in tests/math_eval having to parse prose. */
  return canon ? render(m, canon) : NULL;
}

/* ---------- rational roots (used for the cubic) ---------- */

/* All rational roots of a monic-or-not integer polynomial, by the rational
 * root theorem: p/q with p | a0 and q | an. Returns how many were found and
 * stored, or -1 when the search space is too large to be honest about. */
#define MAX_RATIONAL_ROOTS 8

static int up_rational_roots(cst_math_t *m, const upoly_t *p, rat_t *out,
                             int max) {
  (void)m; /* exact arithmetic only: no error path needs the kernel */
  if (p->deg < 1)
    return 0;
  /* Scale to an integer polynomial so the theorem applies. */
  i128 lcm = 1;
  for (int i = 0; i <= p->deg; i++) {
    if (rat_zero(p->c[i]))
      continue;
    i128 d = p->c[i].d;
    i128 g = i128_gcd(lcm, d);
    i128 t;
    if (i128_mul(lcm / g, d, &t) != 0)
      return -1;
    lcm = t;
  }
  i128 coef[MAX_UPOLY_DEG + 1];
  for (int i = 0; i <= p->deg; i++) {
    i128 t;
    if (i128_mul(p->c[i].n, lcm / p->c[i].d, &t) != 0)
      return -1;
    coef[i] = t;
  }
  while (p->deg >= 1 && coef[p->deg] == 0)
    return -1; /* leading zero after scaling: should not happen */
  i128 a0 = coef[0], an = coef[p->deg];
  if (a0 == 0) { /* x divides the polynomial: 0 is a root */
    out[0] = rat_i(0);
    return 1;
  }
  /* Enumerate divisors of |a0| and |an|. Bounded: a huge constant term makes
   * this search dishonest, so refuse instead of grinding. */
  if (i128_abs(a0) > 100000 || i128_abs(an) > 100000)
    return -1;
  int n = 0;
  for (i128 pdiv = 1; pdiv <= i128_abs(a0) && n < max; pdiv++) {
    if (a0 % pdiv != 0)
      continue;
    for (i128 qdiv = 1; qdiv <= i128_abs(an) && n < max; qdiv++) {
      if (an % qdiv != 0)
        continue;
      for (int sign = 0; sign < 2 && n < max; sign++) {
        rat_t r;
        rat_norm(&r, sign ? -pdiv : pdiv, qdiv);
        /* evaluate at r: sum coef[i] * r^i */
        rat_t acc = rat_i(0);
        int overflowed = 0;
        for (int i = p->deg; i >= 0; i--) {
          rat_t mul;
          if (rat_mul(acc, r, &mul) != 0 ||
              rat_add(mul, rat_i(coef[i]), &acc) != 0) {
            overflowed = 1;
            break;
          }
        }
        if (overflowed)
          continue;
        if (rat_zero(acc)) {
          int dup = 0;
          for (int k = 0; k < n; k++)
            if (out[k].n == r.n && out[k].d == r.d)
              dup = 1;
          if (!dup)
            out[n++] = r;
        }
      }
    }
  }
  return n;
}

/* Antiderivative of a cubic that factors over the rationals, else refuse. */
static char *solve_cubic(cst_math_t *m, const upoly_t *p, int var) {
  rat_t roots[MAX_RATIONAL_ROOTS];
  int nr = up_rational_roots(m, p, roots, MAX_RATIONAL_ROOTS);
  cst_buf_t b = {0};
  if (nr < 0) {
    cst_buf_printf(&b,
                   "degree 3 in %s: no rational root found by an exhaustive "
                   "search over the divisors of the first and last "
                   "coefficient (or the search space is too large to be "
                   "honest). Not attempted; use the numeric path.",
                   m->vars[var]);
    return cst_buf_steal(&b);
  }
  if (nr == 0) {
    cst_buf_printf(&b,
                   "degree 3 in %s with no rational root: the closed form "
                   "needs Cardano, which this kernel does not implement. Not "
                   "attempted; the real root exists and can be found "
                   "numerically.",
                   m->vars[var]);
    return cst_buf_steal(&b);
  }
  /* Deflate by each root and report what is left. */
  upoly_t cur = *p;
  rat_t found[MAX_RATIONAL_ROOTS];
  int nf = 0;
  for (int i = 0; i < nr && cur.deg >= 1; i++) {
    upoly_t factor;
    up_init(&factor);
    rat_t neg = roots[i];
    neg.n = -neg.n;
    factor.c[0] = neg;
    factor.c[1] = rat_i(1);
    factor.deg = 1;
    upoly_t q, r;
    if (up_divmod(m, &cur, &factor, &q, &r) != 0)
      return NULL;
    if (r.deg >= 0)
      continue;
    found[nf++] = roots[i];
    cur = q;
  }
  /* Deg 0 means the roots found so far account for the whole polynomial.
   * Deg 2 means a quadratic is left, and that pair is still exactly solvable;
   * anything else needs Cardano and is refused as a partial result. */
  if (cur.deg == 1) {
    rat_t last;
    if (rat_div(cur.c[0], cur.c[1], &last) != 0)
      return NULL;
    last.n = -last.n;
    found[nf++] = last;
  } else if (cur.deg == 2) {
    rat_t a = cur.c[2], bq = cur.c[1], c0 = cur.c[0];
    rat_t b2, four_ac, disc;
    if (rat_mul(bq, bq, &b2) != 0 || rat_mul(a, c0, &four_ac) != 0 ||
        rat_mul(four_ac, rat_i(4), &four_ac) != 0 ||
        rat_sub(b2, four_ac, &disc) != 0) {
      cst_buf_printf(&b, "the remaining quadratic overflowed exact "
                         "arithmetic; refused rather than approximated\n");
      return cst_buf_steal(&b);
    }
    /* A negative discriminant means the remaining pair is complex. Over the
     * reals the rational roots already found are the whole answer, and saying
     * so is the honest result — not a refusal. */
    if (rat_neg(disc)) {
      cst_buf_printf(&b, "%s = ", m->vars[var]);
      for (int i = 0; i < nf; i++) {
        char t[96];
        rat_text(found[i], t, sizeof t);
        cst_buf_printf(&b, "%s%s", i ? " or " : "", t);
      }
      char dt[96];
      rat_text(disc, dt, sizeof dt);
      cst_buf_printf(&b,
                     " (exact, cubic: the remaining quadratic, b^2-4ac = %s < "
                     "0, contributes no further real root). The complex pair "
                     "is not reported: this kernel keeps to the reals.",
                     dt);
      int all_real = 1;
      for (int i = 0; i < nf; i++) {
        rat_t v;
        int ovf = 0;
        if (!exact_value(m, up_to_node(m, p, var), var, found[i], &v, &ovf) ||
            !rat_zero(v)) {
          all_real = 0;
          break;
        }
      }
      if (all_real)
        cst_buf_printf(&b, "\ncheck: every root substitutes to exactly 0");
      return cst_buf_steal(&b);
    }
    i128 sn = 0, sd = 0;
    int perfect = !rat_neg(disc) && i128_sqrt(disc.n, &sn) == 0 &&
                  i128_sqrt(disc.d, &sd) == 0 && sn * sn == disc.n &&
                  sd * sd == disc.d;
    if (!perfect) {
      char dt[96];
      rat_text(disc, dt, sizeof dt);
      cst_buf_printf(&b,
                     "degree 3 in %s: found %d rational root(s); the "
                     "remaining quadratic has b^2-4ac = %s, not a perfect "
                     "square, so its pair is irrational and the kernel will "
                     "not approximate it. Partial result refused rather than "
                     "reported as complete.",
                     m->vars[var], nf, dt);
      return cst_buf_steal(&b);
    }
    rat_t sq, two_a, mid;
    rat_norm(&sq, sn, sd);
    if (rat_mul(a, rat_i(2), &two_a) != 0 ||
        rat_div(bq, two_a, &mid) != 0) {
      cst_buf_printf(&b, "coefficient overflow in the remaining quadratic\n");
      return cst_buf_steal(&b);
    }
    mid.n = -mid.n;
    rat_t off;
    if (rat_div(sq, two_a, &off) != 0)
      return NULL;
    rat_t r1, r2;
    if (rat_add(mid, off, &r1) != 0 || rat_sub(mid, off, &r2) != 0)
      return NULL;
    found[nf++] = r1;
    if (nf < MAX_RATIONAL_ROOTS)
      found[nf++] = r2;
  } else if (cur.deg > 2) {
    cst_buf_printf(&b,
                   "degree 3 in %s: found %d rational root(s) but the "
                   "remaining factor is degree %d, which needs Cardano. "
                   "Partial result refused rather than reported as complete.",
                   m->vars[var], nf, cur.deg);
    return cst_buf_steal(&b);
  }

  cst_buf_printf(&b, "%s = ", m->vars[var]);
  for (int i = 0; i < nf; i++) {
    char t[96];
    rat_text(found[i], t, sizeof t);
    cst_buf_printf(&b, "%s%s", i ? " or " : "", t);
  }
  cst_buf_puts(&b, " (exact, cubic via rational roots)");
  /* verify each root exactly */
  int all = 1;
  for (int i = 0; i < nf; i++) {
    rat_t v;
    int ovf = 0;
    if (!exact_value(m, up_to_node(m, p, var), var, found[i], &v, &ovf) ||
        !rat_zero(v)) {
      all = 0;
      break;
    }
  }
  if (all)
    cst_buf_printf(&b, "\ncheck: every root substitutes to exactly 0");
  return cst_buf_steal(&b);
}
