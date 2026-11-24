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

/* Forward: the polynomial part of a rational function is integrated by the
 * general path, which is defined further down. */
static node *integ_node(cst_math_t *m, node *n, int var, int depth, int parts);
static node *integrate_rational(cst_math_t *m, node *n, int var, int parts);
static node *integrate_by_parts(cst_math_t *m, node *n, int var, int depth,
                                int parts);

/* Power rule: x^n -> x^(n+1)/(n+1), and 1/x -> ln|x|. */
static node *integrate_power(cst_math_t *m, node *base, int exp, int var) {
  if (base->kind == N_VAR && base->var == var) {
    if (exp == -1) {
      /* ln|x|, not ln(x): the antiderivative of 1/x on either side of 0 is a
       * log of the absolute value. Writing ln(x) and reporting `x != 0` beside
       * it claims the answer holds where x < 0 too, and it does not. */
      node *lnx = func_node(m, F_LN,
                            func_node(m, F_ABS, var_node(m, var)));
      return lnx;
    }
    int n = exp + 1;
    rat_t c;
    rat_norm(&c, cst_i128_from_i64(1), cst_i128_from_int(n));
    node *coef = num_node(m, c);
    /* x^n with n negative has no N_POW spelling here: pow_node's exp field
     * uses -1 as the sentinel for a *symbolic* exponent, so pow_node(x, -2)
     * counts as x^u and every later pass treats it as a different object. A
     * negative power is written as a division instead, the way the parser
     * already stores x^(-2). */
    if (n < 0) {
      node *up = pow_node(m, var_node(m, var), -n);
      return up ? bin_node(m, N_DIV, coef, up) : NULL;
    }
    node *up = pow_node(m, var_node(m, var), n);
    return bin_node(m, N_MUL, coef, up);
  }
  return NULL;
}

/* Antiderivative of n; NULL with m->err naming the shape when not possible. */
static node *integ_node(cst_math_t *m, node *n, int var, int depth,
                        int parts) {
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
    node *a = integ_node(m, n->a, var, depth + 1, parts);
    node *b = integ_node(m, n->b, var, depth + 1, parts);
    if (!a || !b)
      return NULL;
    return bin_node(m, N_ADD, a, b);
  }
  case N_NEG: {
    node *a = integ_node(m, n->a, var, depth + 1, parts);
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
      node *b = integ_node(m, n->b, var, depth + 1, parts);
      return b ? bin_node(m, N_MUL, n->a, b) : NULL;
    }
    if (depends_a && !depends_b) {
      node *a = integ_node(m, n->a, var, depth + 1, parts);
      return a ? bin_node(m, N_MUL, n->b, a) : NULL;
    }
    /* Both sides depend on the variable: try the rational-function path first.
     * (x^3+x)/(x^2+1) and 1/2*x^2/(x^2+1) are products in the tree but single
     * fractions algebraically, and by parts cannot see that: it would look at
     * two factors that both depend on x and re-enter its own (spent) budget.
     * The divmod in integrate_rational is the operation that actually makes
     * the split, so it goes first. */
    {
      char saved2[256];
      snprintf(saved2, sizeof saved2, "%s", m->err);
      m->err[0] = 0;
      node *rat = integrate_rational(m, n, var, parts);
      if (rat)
        return rat;
      snprintf(m->err, sizeof m->err, "%s", saved2);
    }
    /* Both sides depend on the variable: one round of by parts, under the
     * guards documented above. */
    {
      char saved[256];
      snprintf(saved, sizeof saved, "%s", m->err);
      m->err[0] = 0;
      node *bp = integrate_by_parts(m, n, var, depth, parts);
      if (bp)
        return bp;
      /* Keep a reason the guards gave, if they gave one. */
      if (m->err[0])
        return NULL;
      snprintf(m->err, sizeof m->err, "%s", saved);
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
      node *a = integ_node(m, n->a, var, depth + 1, parts);
      return a ? bin_node(m, N_DIV, a, n->b) : NULL;
    }
    /* A constant numerator over a power of a linear expression is the power
     * rule with a negative exponent: 1/x^2 -> -1/x, 1/(x+1)^2 -> -1/(x+1).
     * Without this the shape fell through to partial fractions, where a
     * repeated linear factor was refused — so 1/x^2 was refused while
     * x^(-2) was accepted, two spellings of one integral with two verdicts.
     *
     * "linear" is decided by differentiating the base and asking whether the
     * slope is constant; the antiderivative is then verified by
     * differentiating back, so a base that is not linear cannot slip through
     * silently. */
    {
      int num_dep = 0;
      int seen[MAX_VARS] = {0};
      int maxv = 0;
      collect_vars(n->a, seen, &maxv);
      num_dep = seen[var];
      if (!num_dep) {
        node *powbase = NULL;
        int exp = 0;
        if (n->b->kind == N_VAR && n->b->var == var) {
          exp = 1;
          powbase = n->b;
        } else if (n->b->kind == N_POW && n->b->a && n->b->exp > 0) {
          exp = n->b->exp;
          powbase = n->b->a;
        }
        if (powbase && exp > 0) {
          node *slope = diff_node(m, powbase, var, 0);
          int sd[MAX_VARS] = {0}, smax = 0;
          if (slope)
            slope = canon_node(m, slope);
          if (slope)
            collect_vars(slope, sd, &smax);
          if (slope && !sd[var]) {
            rat_t slope_r;
            int slope_exact = 0;
            {
              poly sp;
              if (poly_from_node(m, slope, &sp) == 0 &&
                  poly_combine(m, &sp) == 0 && sp.n == 1 && !sp.head->mono)
                slope_exact = 1, slope_r = sp.head->coef;
            }
            if (slope_exact && !rat_zero(slope_r)) {
              /* the pole of the base leaves the domain: publish it */
              upoly_t bnum, bden;
              if (up_rational(m, powbase, var, &bnum, &bden, 0) == 0 &&
                  bnum.deg == 1 && bden.deg == 0 && !rat_zero(bden.c[0])) {
                rat_t root;
                if (rat_div(bnum.c[0], bnum.c[1], &root) == 0) {
                  root.n = cst_i128_neg(root.n);
                  char rt[64], cond[MAX_NAME + 80];
                  rat_text(root, rt, sizeof rt);
                  snprintf(cond, sizeof cond, "%s != %s", m->vars[var], rt);
                  cond_note(m, cond);
                }
              }
              rat_t c;
              /* ∫ base^-k = -1/((k-1) * a * base^(k-1)) for k > 1; k = 1 is
               * the logarithm, handled below. */
              if (exp == 1) {
                node *anti = integrate_power(m, powbase, -1, var);
                if (anti)
                  return bin_node(m, N_MUL, n->a, anti);
              } else {
                rat_norm(&c, cst_i128_from_i64(-1), cst_i128_from_int(exp - 1));
                node *coef = num_node(m, c);
                node *up = pow_node(m, powbase, exp - 1);
                node *den = up ? bin_node(m, N_MUL, up, slope) : NULL;
                node *quot = den ? bin_node(m, N_DIV, coef, den) : NULL;
                node *out = quot ? bin_node(m, N_MUL, n->a, quot) : NULL;
                if (out)
                  return out;
              }
            }
          }
        }
      }
    }
    /* cancel first: (x^2-1)/(x-1) integrates as x+1 */
    node *c = cancel_common_factor(m, n, var);
    if (c) {
      node *r = integ_node(m, c, var, depth + 1, parts);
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
        /* The log is only valid off the pole, and the answer no longer shows
         * the denominator: publish it the way cancellation does. */
        rat_t pole;
        if (rat_div(den.c[0], den.c[1], &pole) == 0) {
          pole.n = cst_i128_neg(pole.n);
          char pt[96], cond[MAX_NAME + 80];
          rat_text(pole, pt, sizeof pt);
          snprintf(cond, sizeof cond, "%s != %s", m->vars[var], pt);
          cond_note(m, cond);
        }
        /* ln|a x + b| for the same reason as ln|x| above: the log is real on
         * both sides of the pole. */
        node *ln = func_node(m, F_LN,
                             func_node(m, F_ABS, up_to_node(m, &den, var)));
        return bin_node(m, N_MUL, num_node(m, scale), ln);
      }
    }
    /* Partial fractions: a proper rational function whose denominator splits
     * into distinct rational linear factors and an irrational-less quadratic.
     * Whatever it cannot split it refuses by name, so that message is kept:
     * overwriting it with the generic one below would hide the one fact the
     * reader needs (which shape was out of reach). */
    char why[256];
    snprintf(why, sizeof why, "%s", m->err);
    node *pf = integrate_rational(m, n, var, parts);
    if (pf)
      return pf;
    if (m->err[0])
      return NULL; /* a specific refusal is more useful than the generic one */
    snprintf(m->err, sizeof m->err,
             "integration of a general rational function is not implemented "
             "(it needs partial fractions); this kernel handles polynomials, "
             "1/x, k/(a*x+b) and table entries only");
    (void)why;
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
    /* A constant base with a symbolic exponent: ∫a^x dx = a^x / ln(a), and for
     * a^(k*x+c) the same divided by k. e^x is spelled exactly this way (F_E
     * with a symbolic exponent), so without this branch the most common
     * exponential integral was refused as a "negative power of a compound
     * expression".
     *
     * Only a base known to be positive and not 1 qualifies: ∫a^x is real only
     * for a > 0, and a = 1 is x, not a^x/ln(1). */
    if (n->exp < 0 && n->b && n->a) {
      int seenb[MAX_VARS] = {0}, maxvb = 0;
      collect_vars(n->b, seenb, &maxvb);
      int seena[MAX_VARS] = {0}, maxva = 0;
      collect_vars(n->a, seena, &maxva);
      if (seenb[var] && !seena[var]) {
        int pos = (n->a->kind == N_FUNC && n->a->fn == F_E) ||
                  (n->a->kind == N_NUM && !cst_i128_is_neg(n->a->num.n) &&
                   !cst_i128_is_zero(n->a->num.n) &&
                   !cst_i128_eq(n->a->num.n, n->a->num.d));
        if (!pos) {
          char vn[MAX_NAME];
          snprintf(vn, sizeof vn, "%s", m->vars[var]);
          snprintf(m->err, sizeof m->err,
                   "integration of a^(%s) needs a base known to be positive "
                   "and not 1; only e and such constants qualify, and this "
                   "base is neither", vn);
          return NULL;
        }
        /* d/dvar of the exponent must be constant: a^(k*x+c) -> a^(...)/(k ln a) */
        node *dn = diff_node(m, n->b, var, 0);
        /* The raw product rule leaves `0*x + 2*1` for d(2x), which still
         * mentions x. Canonicalise before asking whether x survives. */
        if (dn)
          dn = canon_node(m, dn);
        int seend[MAX_VARS] = {0}, maxvd = 0;
        if (dn)
          collect_vars(dn, seend, &maxvd);
        if (!dn || seend[var]) {
          char vn[MAX_NAME];
          snprintf(vn, sizeof vn, "%s", m->vars[var]);
          snprintf(m->err, sizeof m->err,
                   "integration of a^(u) needs u linear in %s; this exponent "
                   "is not, and the substitution it would need is not "
                   "implemented", vn);
          return NULL;
        }
        node *lnbase = func_node(m, F_LN, n->a);
        node *quot = lnbase ? bin_node(m, N_MUL, lnbase, dn) : NULL;
        if (quot)
          return bin_node(m, N_DIV, n, quot);
        return NULL;
      }
    }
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
    /* ∫ f(a*x + b) dx = F(a*x + b)/a. The chain rule in reverse for the one
     * substitution this kernel can do exactly: a linear argument. Before this
     * `∫ sin 2x` was refused as "a compound argument (that needs
     * substitution)" even though the substitution is a division by 2.
     *
     * "Linear" is decided by differentiating the argument and asking whether
     * the slope is a non-zero rational; the answer is then confirmed by
     * differentiating back, so a nonlinear argument cannot slip through. */
    node *arg = n->a;
    if (!arg)
      return NULL;
    rat_t slope;
    int have_slope = 0;
    if (arg->kind == N_VAR && arg->var == var) {
      slope = rat_i(cst_i128_from_i64(1));
      have_slope = 1;
    } else {
      node *dg = diff_node(m, arg, var, 0);
      if (dg)
        dg = canon_node(m, dg);
      if (dg && dg->kind == N_NUM && !rat_zero(dg->num)) {
        slope = dg->num;
        have_slope = 1;
      }
    }
    if (!have_slope) {
      char vn[64];
      snprintf(vn, sizeof vn, "%s", m->vars[var]);
      snprintf(m->err, sizeof m->err,
               "integration of %s(...) is only implemented for %s(%s) and for "
               "a linear argument (that is the one substitution this kernel "
               "does exactly); this argument is neither",
               FN_NAME[n->fn], FN_NAME[n->fn], vn);
      return NULL;
    }
    node *F = NULL;
    switch (n->fn) {
    case F_SIN: /* ∫sin = -cos */
      F = un_node(m, N_NEG, func_node(m, F_COS, arg));
      break;
    case F_COS: /* ∫cos = sin */
      F = func_node(m, F_SIN, arg);
      break;
    case F_EXP: /* ∫e^x = e^x */
      F = func_node(m, F_EXP, arg);
      break;
    case F_TAN: /* ∫tan = -ln|cos| */
      /* Not -ln(cos u): that is the antiderivative of tan u only where
       * cos u > 0. On the intervals where cos u < 0 the true antiderivative is
       * -ln(-cos u) = -ln|cos u|. The kernel now has an abs atom, so the
       * honest form is expressible, and it needs no domain note: it is valid
       * on every interval where tan is. */
      F = un_node(m, N_NEG,
                  func_node(m, F_LN,
                            func_node(m, F_ABS, func_node(m, F_COS, arg))));
      break;
    case F_ATAN: /* ∫atan = x atan x - ln(1+x^2)/2 */
    {
      /* The linear-argument branch above already decided arg is linear, so its
       * own node is what the table entry is applied to — arg, not a freshly
       * built var node. */
      node *a2 = pow_node(m, arg, 2);
      node *ln = func_node(m, F_LN,
                           bin_node(m, N_ADD, int_node(m, cst_i128_from_i64(1)),
                                    a2));
      rat_t half;
      rat_norm(&half, cst_i128_from_i64(1), cst_i128_from_i64(2));
      node *term2 = bin_node(m, N_MUL, num_node(m, half), ln);
      F = bin_node(m, N_ADD,
                   bin_node(m, N_MUL, arg, func_node(m, F_ATAN, arg)),
                   un_node(m, N_NEG, term2));
      break;
    }
    case F_LN: /* ∫ln = x ln x - x */
      F = bin_node(m, N_ADD, bin_node(m, N_MUL, arg, func_node(m, F_LN, arg)),
                   un_node(m, N_NEG, arg));
      break;
    default:
      snprintf(m->err, sizeof m->err,
               "integration of %s is not implemented", FN_NAME[n->fn]);
      return NULL;
    }
    if (!F)
      return NULL;
    /* divide by the slope: 1/a for a bare linear argument is 1 */
    rat_t inv;
    if (cst_i128_eq(slope.n, slope.d)) /* a == 1 */
      return F;
    if (rat_div(rat_i(cst_i128_from_i64(1)), slope, &inv) != 0)
      return NULL;
    return bin_node(m, N_MUL, num_node(m, inv), F);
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
  node *F = integ_node(m, n, vi, 0, 0);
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
  i128 lcm = cst_i128_from_i64(1);
  for (int i = 0; i <= p->deg; i++) {
    if (rat_zero(p->c[i]))
      continue;
    i128 d = p->c[i].d;
    i128 g = i128_gcd(lcm, d);
    i128 t;
    if (i128_mul(cst_i128_div(lcm, g), d, &t) != 0)
      return -1;
    lcm = t;
  }
  i128 coef[MAX_UPOLY_DEG + 1];
  for (int i = 0; i <= p->deg; i++) {
    i128 t;
    if (i128_mul(p->c[i].n, cst_i128_div(lcm, p->c[i].d), &t) != 0)
      return -1;
    coef[i] = t;
  }
  while (p->deg >= 1 && cst_i128_is_zero(coef[p->deg]))
    return -1; /* leading zero after scaling: should not happen */
  i128 a0 = coef[0], an = coef[p->deg];
  if (cst_i128_is_zero(a0)) { /* x divides the polynomial: 0 is a root */
    out[0] = rat_i(cst_i128_from_i64(0));
    return 1;
  }
  /* Enumerate divisors of |a0| and |an|. Bounded: a huge constant term makes
   * this search dishonest, so refuse instead of grinding. */
  if (cst_i128_cmp(i128_abs(a0), cst_i128_from_i64(100000)) > 0 ||
      cst_i128_cmp(i128_abs(an), cst_i128_from_i64(100000)) > 0)
    return -1;
  int n = 0;
  int64_t a0n = cst_i128_to_i64(i128_abs(a0));
  int64_t ann = cst_i128_to_i64(i128_abs(an));
  for (int64_t pdiv = 1; pdiv <= a0n && n < max; pdiv++) {
    if (!cst_i128_is_zero(cst_i128_mod(a0, cst_i128_from_i64(pdiv))))
      continue;
    for (int64_t qdiv = 1; qdiv <= ann && n < max; qdiv++) {
      if (!cst_i128_is_zero(cst_i128_mod(an, cst_i128_from_i64(qdiv))))
        continue;
      for (int sign = 0; sign < 2 && n < max; sign++) {
        rat_t r;
        rat_norm(&r, cst_i128_from_i64(sign ? -pdiv : pdiv), cst_i128_from_i64(qdiv));
        /* evaluate at r: sum coef[i] * r^i */
        rat_t acc = rat_i(cst_i128_from_i64(0));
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
            if (cst_i128_eq(out[k].n, r.n) && cst_i128_eq(out[k].d, r.d))
              dup = 1;
          if (!dup)
            out[n++] = r;
        }
      }
    }
  }
  return n;
}

/* ---------- integration by parts, one round ----------
 *
 * ∫u dv = uv - ∫v du, with u chosen by LIATE and the recursion allowed
 * exactly once (parts == 0 on entry, the re-entrant call gets parts == 1 and
 * may not use this path again). The bound is deliberate:
 *
 *  - x*e^x, x*sin(x), x*cos(x), x*ln(x), x*atan(x) all finish in one round;
 *    the inner integral is a table entry.
 *  - x^2*e^x would need two rounds. Refusing it is better than a depth limit
 *    that turns into a silent truncation: the requested answer and a partial
 *    answer look identical in a derivation.
 *  - e^x*sin(x) needs the two-round trick where the integral reappears and is
 *    solved by moving it across. Not done here, and said so by name.
 *
 * Two guards keep it from being a way to loop:
 *
 *  1. dv must already be integrable on its own, checked by calling the
 *     ordinary path before committing. If it is not, nothing is attempted.
 *  2. The remaining integral must be *simpler* than the original: its
 *     expression tree must be strictly smaller. Without this, a bad u/dv
 *     choice re-enters with an equal-or-bigger tree and the depth counter
 *     becomes the only thing ending the loop — which is how a CAS ends up
 *     printing a refusal instead of the answer it almost had.
 */

/* LIATE rank: lower is a better u. Logarithmic beats inverse trig beats
 * algebraic beats trig beats exponential, and a constant is only picked when
 * there is nothing else. */
static int liate_rank(const node *n) {
  if (!n)
    return 9;
  switch (n->kind) {
  case N_FUNC:
    switch (n->fn) {
    case F_LN:
      return 0; /* L */
    case F_ASIN:
    case F_ACOS:
    case F_ATAN:
      return 1; /* I */
    case F_SIN:
    case F_COS:
    case F_TAN:
      return 3; /* T */
    case F_EXP:
      return 4; /* E */
    default:
      return 2; /* sqrt and anything else: algebraic-ish */
    }
  case N_VAR:
  case N_POW:
    return 2; /* A */
  case N_MUL:
  case N_DIV:
    return 2;
  case N_NUM:
    return 8; /* a constant makes a poor u, a fine dv */
  default:
    return 2;
  }
}

/* ∫ by parts, one round. Returns NULL without touching m->err when this path
 * does not apply, so the caller can report the product refusal instead. */
static node *integrate_by_parts(cst_math_t *m, node *n, int var, int depth,
                                int parts) {
  if (parts > 0)
    return NULL; /* the one-round budget is spent */
  node *u = NULL, *dv = NULL;
  /* Try the two assignments in LIATE order. The split is asymmetric on
   * purpose: only a product's own operands are considered, never a deeper
   * regrouping, because regrouping is where the tree can grow. */
  if (liate_rank(n->a) <= liate_rank(n->b)) {
    u = n->a;
    dv = n->b;
  } else {
    u = n->b;
    dv = n->a;
  }
  /* Guard 1: dv must integrate on its own before anything is committed. */
  char saved[256];
  snprintf(saved, sizeof saved, "%s", m->err);
  m->err[0] = 0;
  node *v = integ_node(m, dv, var, depth + 1, parts + 1);
  if (!v) {
    snprintf(m->err, sizeof m->err, "%s", saved);
    return NULL;
  }
  node *du = diff_node(m, u, var, 0);
  if (!du) {
    snprintf(m->err, sizeof m->err, "%s", saved);
    return NULL;
  }
  /* du == 0 means u was a constant in var: the constant-factor path in the
   * caller should have taken it, so this is not a parts problem. */
  node *zero = int_node(m, cst_i128_from_i64(0));
  char *dut = canon_text(m, du);
  char *zt = zero ? canon_text(m, zero) : NULL;
  int du_zero = dut && zt && strcmp(dut, zt) == 0;
  free(dut);
  free(zt);
  if (du_zero) {
    snprintf(m->err, sizeof m->err, "%s", saved);
    return NULL;
  }
  /* No size comparison here. Termination is already guaranteed by the parts
   * budget (a re-entrant call cannot use this path again) and by the depth
   * cap, and a tree-size test would be a *wrong* proxy: x*atan(x) reduces to
   * x^2/(2(1+x^2)), which is bigger but integrates through partial fractions.
   * Rejecting it on size refused an answer the kernel could actually produce. */
  /* No reshaping of the remainder. Two attempts at it (canon_best_in, then
   * up_rational) both made things worse: canon_best_in prefers the shorter
   * spelling and picks the product form, and up_rational rejects a product
   * that nests a division. The plain canonical form is what the integrator
   * reads, and a product of two variable-dependent factors simply is not
   * handled in the second round — that is a stated limit, not a bug to paper
   * over with a rewrite whose preconditions are not checked. */
  node *rest = bin_node(m, N_MUL, v, du);
  if (!rest) {
    snprintf(m->err, sizeof m->err, "%s", saved);
    return NULL;
  }
  node *restC = canon_node(m, rest);
  if (restC)
    rest = restC;
  node *restF = integ_node(m, rest, var, depth + 1, parts + 1);
  if (!restF) {
    if (!m->err[0])
      snprintf(m->err, sizeof m->err,
               "by parts reduced the integrand to a form this kernel cannot "
               "integrate: not attempted further");
    return NULL;
  }
  m->err[0] = 0;
  node *uv = bin_node(m, N_MUL, u, v);
  if (!uv)
    return NULL;
  return bin_node(m, N_ADD, uv, un_node(m, N_NEG, restF));
}

/* ---------- partial fractions ----------
 *
 * A proper rational function whose denominator splits into distinct rational
 * linear factors and irreducible quadratics integrates term by term:
 *
 *     A/(x-r)        ->  A ln(x - r)
 *     (Bx+C)/(x^2+a^2) ->  ... ->  arctan(x/a)
 *
 * Three boundaries are held deliberately:
 *
 * 1. Degrees above 2 in the denominator are factored only as far as the
 *    rational-root search and the quadratic formula take them. A quartic that
 *    does not split that way (x^4 + x + 1) is REFUSED by name, never
 *    approximated: a made-up factor would produce an antiderivative that
 *    differentiates back to something else, and the acceptance test would
 *    catch it only after the work was done.
 * 2. Repeated factors are refused. 1/(x-1)^2 needs an A/(x-1) + B/(x-1)^2
 *    split, and the log-only handler below would give the wrong answer for
 *    the second one — so it says so instead.
 * 3. Complex (irrational or negative-discriminant-without-rational-part)
 *    quadratics go to a stated refusal, not to an invented arctan.
 */

/* Evaluate a polynomial at a rational point, exactly. */
static int up_eval_at(cst_math_t *m, const upoly_t *p, rat_t x, rat_t *out) {
  rat_t acc = rat_i(cst_i128_from_i64(0));
  for (int i = p->deg; i >= 0; i--) {
    rat_t t;
    if (rat_mul(acc, x, &t) != 0 || rat_add(t, p->c[i], &acc) != 0) {
      snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
      return -1;
    }
  }
  (void)m;
  *out = acc;
  return 0;
}

/* Divide out one linear factor (x - r) and return the quotient. */
static int up_deflate_linear(cst_math_t *m, const upoly_t *p, rat_t r,
                             upoly_t *q) {
  upoly_t f;
  up_init(&f);
  rat_t neg = r;
  neg.n = cst_i128_neg(neg.n);
  f.c[0] = neg;
  f.c[1] = rat_i(cst_i128_from_i64(1));
  f.deg = 1;
  upoly_t rem;
  if (up_divmod(m, p, &f, q, &rem) != 0)
    return -1;
  if (rem.deg >= 0 && !rat_zero(rem.c[0]))
    return -1; /* r was not a root after all */
  return 0;
}

/* A term of the decomposition, already in integrable shape. */
typedef struct {
  rat_t coef;  /* the A in A/(x - r) or A/(x^2 + s), or the B when lin */
  rat_t root;  /* the pole, when lin */
  rat_t s;     /* x^2 + s, when !lin  (s > 0, so p^2 - 4q < 0 with p == 0) */
  rat_t shift; /* (x + shift)^2 + s, when the quadratic was not centred */
  /* The quadratic's leading coefficient. The residue split gives B and C for
   * (Bx + C)/Q(x) with Q not necessarily monic, so Q = a*((x+shift)^2 + s) and
   * every coefficient below has to be divided by a. Leaving it out made
   * integrate 1/(2x^2+2) return atan(x) — right shape, wrong by a factor of 2,
   * and the differentiate-back check caught it. */
  rat_t lead;
  int lin;
} pf_term;

#define MAX_PF_TERMS 16

/* Split num/den into terms. Returns the number of terms, or -1 with m->err
 * naming the shape it could not handle. Only proper fractions (deg num <
 * deg den) are accepted; the caller divides out the polynomial part first. */
static int partial_fractions(cst_math_t *m, const upoly_t *num,
                             const upoly_t *den, int var, pf_term *out,
                             int max, rat_t *rest) {
  (void)num; /* the residues are solved later, from the whole denominator */
  upoly_t cur = *den;
  int n = 0;
  /* Peel linear factors while the rational-root search finds them. */
  while (cur.deg > 0) {
    rat_t roots[MAX_RATIONAL_ROOTS];
    int nr = up_rational_roots(m, &cur, roots, MAX_RATIONAL_ROOTS);
    if (nr < 0) {
      snprintf(m->err, sizeof m->err,
               "the denominator is degree %d and its rational roots could not "
               "be enumerated, so it cannot be split into partial fractions "
               "here (no approximation is attempted)", cur.deg);
      return -1;
    }
    if (nr == 0)
      break; /* no more linear factors over the rationals */
    rat_t r = roots[0];
    /* The factor must actually divide; up_rational_roots already checked, but
     * a non-monic leading coefficient can still leave a remainder. */
    upoly_t q;
    if (up_deflate_linear(m, &cur, r, &q) != 0)
      break;
    /* Repeated factor: (x-r) divides q too. Refuse by name rather than emit a
     * log that is wrong for the repeated part. */
    rat_t at;
    if (up_eval_at(m, &q, r, &at) == 0 && rat_zero(at)) {
      char rt[64];
      rat_text(r, rt, sizeof rt);
      snprintf(m->err, sizeof m->err,
               "repeated linear factor (x - %s)^k: repeated factors need a "
               "different decomposition and this kernel does not do it",
               rt);
      return -1;
    }
    if (n >= max) {
      snprintf(m->err, sizeof m->err,
               "the denominator splits into more than %d partial fractions",
               max);
      return -1;
    }
    out[n].lin = 1;
    out[n].root = r;
    n++;
    cur = q;
  }
  /* What is left is either a constant (all factors found) or a quadratic that
   * the rational search cannot touch. */
  if (cur.deg == 2) {
    rat_t a = cur.c[2], b = cur.c[1], c = cur.c[0];
    rat_t disc, four_ac, b2;
    if (rat_mul(b, b, &b2) != 0 || rat_mul(a, c, &four_ac) != 0 ||
        rat_mul(four_ac, rat_i(cst_i128_from_i64(4)), &four_ac) != 0 ||
        rat_sub(b2, four_ac, &disc) != 0) {
      snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
      return -1;
    }
    if (!rat_neg(disc)) {
      snprintf(m->err, sizeof m->err,
               "the remaining quadratic has a non-negative discriminant but "
               "no rational root, so its roots are irrational: this kernel "
               "will not invent the surd form here");
      return -1;
    }
    /* (b/(2a)) is the centre; complete the square exactly when it is nice and
     * refuse otherwise, because arctan of a shifted argument is fine but a
     * irrational shift is not something to guess. */
    rat_t two_a, shift, s, t;
    if (rat_mul(rat_i(cst_i128_from_i64(2)), a, &two_a) != 0 || rat_div(b, two_a, &shift) != 0 ||
        rat_mul(shift, shift, &t) != 0 || rat_div(c, a, &s) != 0 ||
        rat_sub(s, t, &s) != 0) {
      snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
      return -1;
    }
    if (rat_neg(s)) {
      snprintf(m->err, sizeof m->err,
               "internal: completed square came out negative for a quadratic "
               "with a negative discriminant");
      return -1;
    }
    if (n >= max) {
      snprintf(m->err, sizeof m->err, "too many partial-fraction terms");
      return -1;
    }
    out[n].lin = 0;
    out[n].s = s;
    out[n].shift = shift;
    out[n].lead = a;
    n++;
    cur.deg = 0;
    cur.c[0] = rat_i(cst_i128_from_i64(1));
  }
  if (cur.deg > 0) {
    snprintf(m->err, sizeof m->err,
             "the denominator is degree %d after removing every rational "
             "linear factor, and what remains is not a quadratic: this kernel "
             "does not factor it (x^4 + x + 1 has no decomposition here)",
             cur.deg);
    return -1;
  }
  *rest = cur.c[0]; /* the constant the factors were scaled by */
  (void)var;
  return n;
}

/* ---- the small polynomial algebra the residue solve needs ---- */

static int up_add2(cst_math_t *m, const upoly_t *a, const upoly_t *b,
                   upoly_t *out) {
  up_init(out);
  int d = a->deg > b->deg ? a->deg : b->deg;
  for (int i = 0; i <= d; i++) {
    rat_t x = i <= a->deg ? a->c[i] : rat_i(cst_i128_from_i64(0));
    rat_t y = i <= b->deg ? b->c[i] : rat_i(cst_i128_from_i64(0));
    if (rat_add(x, y, &out->c[i]) != 0) {
      snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
      return -1;
    }
  }
  out->deg = d;
  up_trim(out);
  return 0;
}

static int up_scale(cst_math_t *m, const upoly_t *a, rat_t k, upoly_t *out) {
  up_init(out);
  for (int i = 0; i <= a->deg; i++)
    if (rat_mul(a->c[i], k, &out->c[i]) != 0) {
      snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
      return -1;
    }
  out->deg = a->deg;
  up_trim(out);
  return 0;
}

static void up_deriv(const upoly_t *a, upoly_t *out) {
  up_init(out);
  for (int i = 1; i <= a->deg; i++) {
    rat_t t;
    rat_norm(&t, cst_i128_from_int(i), cst_i128_from_i64(1));
    rat_mul(a->c[i], t, &out->c[i - 1]);
  }
  out->deg = a->deg - 1;
  up_trim(out);
}

/* Exact residue solve.
 *
 * With den = k * L(x) * Q(x) (L the linear factors, Q the irreducible
 * quadratic, either possibly absent) and a proper numerator num:
 *
 *     num/den = sum_i A_i/(x - r_i) + (B x + C)/Q(x)
 *
 * Evaluating the cleared equation at x = r_i gives the cover-up rule
 * A_i = num(r_i)/den'(r_i), which is exact and needs no linear system. The
 * quadratic part is then whatever is left over, obtained by exact polynomial
 * division rather than by fitting coefficients. */
static int pf_residues(cst_math_t *m, const upoly_t *num, const upoly_t *den,
                       pf_term *t, int nt, int var, rat_t rest) {
  upoly_t dp;
  up_deriv(den, &dp);
  int nq = -1;
  for (int i = 0; i < nt; i++)
    if (!t[i].lin)
      nq = i;
  /* The product of every linear factor, for the leftover division. */
  upoly_t L;
  up_init(&L);
  L.c[0] = rat_i(cst_i128_from_i64(1));
  L.deg = 0;
  for (int i = 0; i < nt; i++) {
    if (!t[i].lin)
      continue;
    upoly_t f, r;
    up_init(&f);
    rat_t neg = t[i].root;
    neg.n = cst_i128_neg(neg.n);
    f.c[0] = neg;
    f.c[1] = rat_i(cst_i128_from_i64(1));
    f.deg = 1;
    if (up_mul(m, &L, &f, &r) != 0)
      return -1;
    L = r;
  }
  /* Accumulate sum_i A_i * L/(x - r_i) as one polynomial. */
  upoly_t S;
  up_init(&S);
  S.c[0] = rat_i(cst_i128_from_i64(0));
  S.deg = -1;
  for (int i = 0; i < nt; i++) {
    if (!t[i].lin)
      continue;
    rat_t nr, dr, ai;
    if (up_eval_at(m, num, t[i].root, &nr) != 0 ||
        up_eval_at(m, &dp, t[i].root, &dr) != 0)
      return -1;
    if (rat_zero(dr)) {
      snprintf(m->err, sizeof m->err,
               "a pole of the denominator has a vanishing derivative: "
               "repeated factors are not handled");
      return -1;
    }
    if (rat_div(nr, dr, &ai) != 0) {
      snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
      return -1;
    }
    t[i].coef = ai;
    /* L/(x - r_i): divide L by that factor exactly. */
    upoly_t f, q, rem;
    up_init(&f);
    rat_t neg = t[i].root;
    neg.n = cst_i128_neg(neg.n);
    f.c[0] = neg;
    f.c[1] = rat_i(cst_i128_from_i64(1));
    f.deg = 1;
    if (up_divmod(m, &L, &f, &q, &rem) != 0)
      return -1;
    upoly_t part;
    if (up_scale(m, &q, ai, &part) != 0)
      return -1;
    upoly_t sum;
    if (up_add2(m, &S, &part, &sum) != 0)
      return -1;
    S = sum;
  }
  if (nq < 0)
    return 0; /* every factor was linear: the residues are the whole answer */
  /* den = k*L*Q, so cleared: num = k*Q*S + k*L*(Bx+C).
   * Hence k*L*(Bx+C) = num - k*Q*S, and dividing by k*L gives Bx+C. */
  upoly_t qpoly;
  up_init(&qpoly);
  qpoly.c[0] = t[nq].s;
  qpoly.c[2] = rat_i(cst_i128_from_i64(1));
  qpoly.deg = 2;
  if (!rat_zero(t[nq].shift)) {
    /* Q(x) = x^2 + 2*shift*x + (shift^2 + s): the completed square shifted. */
    rat_t two;
    rat_t s2, sq;
    if (rat_mul(rat_i(cst_i128_from_i64(2)), t[nq].shift, &two) == 0)
      qpoly.c[1] = two;
    if (rat_mul(t[nq].shift, t[nq].shift, &sq) != 0 ||
        rat_add(sq, t[nq].s, &s2) != 0) {
      snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
      return -1;
    }
    qpoly.c[0] = s2;
  }
  upoly_t kQ, kQS, first;
  if (up_scale(m, &qpoly, rest, &kQ) != 0 ||
      up_mul(m, &kQ, &S, &kQS) != 0 ||
      up_sub_scaled(m, (upoly_t *)num, &kQS, rat_i(cst_i128_from_i64(1)), &first) != 0)
    return -1;
  upoly_t kL, quotient, rem2;
  if (up_scale(m, &L, rest, &kL) != 0 ||
      up_divmod(m, &first, &kL, &quotient, &rem2) != 0)
    return -1;
  if (rem2.deg >= 0) {
    snprintf(m->err, sizeof m->err,
             "internal: the quadratic part did not divide out exactly, so the "
             "decomposition is not trusted and is refused");
    return -1;
  }
  if (quotient.deg > 1) {
    snprintf(m->err, sizeof m->err,
             "internal: the leftover numerator for the quadratic is degree %d, "
             "expected at most 1",
             quotient.deg);
    return -1;
  }
  rat_t bco = quotient.deg >= 1 ? quotient.c[1] : rat_i(cst_i128_from_i64(0));
  rat_t cco = quotient.deg >= 0 ? quotient.c[0] : rat_i(cst_i128_from_i64(0));
  t[nq].coef = bco;    /* B: the x coefficient of the numerator */
  t[nq].root = cco;    /* reused field: C, the constant term */
  (void)var;
  return 0;
}

/* Integrate one partial-fraction term.
 *
 *   A/(x - r)       -> A ln(x - r)
 *   (Bx + C)/Q(x)   -> (B/2) ln(Q) + (C - B*shift)/sqrt(s) * atan((x+shift)/sqrt(s))
 *
 * The log is written ln(...) without bars because this kernel has no abs atom;
 * the pole itself is published through cst_math_conditions(), so the caller
 * sees "x != r" rather than a silently narrowed domain.
 *
 * Only the centred-free cases are produced: Q is written (x+shift)^2 + s with
 * s > 0, so atan's argument is (x+shift)/sqrt(s). When s is not a perfect
 * square, sqrt(s) is irrational and the answer would need it — refused, not
 * approximated. */
static node *integrate_pf_term(cst_math_t *m, const pf_term *t, int var) {
  node *x = var_node(m, var);
  if (t->lin) {
    if (rat_zero(t->coef))
      return int_node(m, cst_i128_from_i64(0));
    /* x - r: the factor is written the way a reader expects, so the log's
     * argument is the pole's own factor and the "x != r" condition lines up
     * with what is printed. */
    node *arg = bin_node(m, N_ADD, x, num_node(m, (rat_t){cst_i128_neg(t->root.n), t->root.d}));
    if (!arg)
      return NULL;
    node *ln = func_node(m, F_LN, func_node(m, F_ABS, arg));
    if (!ln)
      return NULL;
    if (rat_one(t->coef))
      return ln;
    return bin_node(m, N_MUL, num_node(m, t->coef), ln);
  }
  /* quadratic: split Bx + C into (B/2)*2(x+shift) + (C - B*shift), then divide
   * the whole thing by the leading coefficient a, because Q = a*((x+shift)^2+s)
   * and the residues were solved against Q itself. */
  rat_t half, bshift, residual;
  if (rat_mul(t->coef, t->shift, &bshift) != 0 ||
      rat_sub(t->root, bshift, &residual) != 0) {
    snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
    return NULL;
  }
  rat_t two_a;
  if (rat_mul(rat_i(cst_i128_from_i64(2)), t->lead, &two_a) != 0 || rat_zero(two_a)) {
    snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
    return NULL;
  }
  /* B/(2a) for the log, residual/(a*sqrt(s)) for the arctan. Both denominators
   * are built once here so neither can forget the a. */
  if (rat_div(t->coef, two_a, &half) != 0) {
    snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
    return NULL;
  }
  node *acc = NULL;
  if (!rat_zero(half)) {
    /* (B/2) ln((x+shift)^2 + s) */
    node *shifted = bin_node(m, N_ADD, x, num_node(m, t->shift));
    node *sq = shifted ? pow_node(m, shifted, 2) : NULL;
    node *plus = sq ? bin_node(m, N_ADD, sq, num_node(m, t->s)) : NULL;
    node *ln = plus ? func_node(m, F_LN, plus) : NULL;
    if (!ln) {
      snprintf(m->err, sizeof m->err, "could not build the log term");
      return NULL;
    }
    acc = rat_one(half) ? ln : bin_node(m, N_MUL, num_node(m, half), ln);
    if (!acc)
      return NULL;
  }
  if (!rat_zero(residual)) {
    /* (residual/sqrt(s)) atan((x+shift)/sqrt(s)) — needs sqrt(s) rational. */
    i128 sn = cst_i128_from_i64(0), sd = cst_i128_from_i64(0);
    if (cst_i128_cmp(t->s.n, cst_i128_from_i64(0)) <= 0 || i128_sqrt(t->s.n, &sn) != 0 || !cst_i128_eq(cst_i128_mul_expr(sn, sn), t->s.n) ||
        i128_sqrt(t->s.d, &sd) != 0 || !cst_i128_eq(cst_i128_mul_expr(sd, sd), t->s.d)) {
      char st[64];
      rat_text(t->s, st, sizeof st);
      snprintf(m->err, sizeof m->err,
               "the quadratic's completed square has s = %s, whose square "
               "root is irrational: the arctan term would need it, and this "
               "kernel will not approximate it",
               st);
      return NULL;
    }
    rat_t root_s, coef, a_root_s;
    rat_norm(&root_s, sn, sd);
    /* (C - B*shift) / (a * sqrt(s)): the a is the quadratic's leading
     * coefficient, which is not 1 whenever the factor was written as 2x^2+2
     * rather than x^2+1. */
    if (rat_mul(t->lead, root_s, &a_root_s) != 0 ||
        rat_div(residual, a_root_s, &coef) != 0) {
      snprintf(m->err, sizeof m->err, "exact coefficients overflowed");
      return NULL;
    }
    node *shifted = bin_node(m, N_ADD, x, num_node(m, t->shift));
    node *arg = shifted && !rat_one(root_s)
                    ? bin_node(m, N_DIV, shifted, num_node(m, root_s))
                    : shifted;
    node *at = arg ? func_node(m, F_ATAN, arg) : NULL;
    if (!at) {
      snprintf(m->err, sizeof m->err, "could not build the arctan term");
      return NULL;
    }
    node *term = rat_one(coef) ? at : bin_node(m, N_MUL, num_node(m, coef), at);
    if (!term)
      return NULL;
    acc = acc ? bin_node(m, N_ADD, acc, term) : term;
  }
  return acc ? acc : int_node(m, cst_i128_from_i64(0));
}

/* A rational function integrated through its partial fractions. Returns NULL
 * and sets m->err when the denominator does not split, and also when the
 * resulting antiderivative fails the differentiate-back check the caller
 * applies. */
static node *integrate_rational(cst_math_t *m, node *n, int var, int parts) {
  upoly_t num, den;
  if (up_rational(m, n, var, &num, &den, 0) != 0)
    return NULL;
  if (den.deg <= 0)
    return NULL; /* not a denominator at all: nothing to split */
  /* 1. Polynomial part: divmod, so only a proper fraction is decomposed. */
  upoly_t poly, proper;
  if (up_divmod(m, &num, &den, &poly, &proper) != 0)
    return NULL;
  node *acc = NULL;
  if (poly.deg >= 0) {
    node *pn = up_to_node(m, &poly, var);
    if (!pn)
      return NULL;
    acc = integ_node(m, pn, var, 0, parts);
    if (!acc)
      return NULL;
  }
  if (proper.deg < 0)
    return acc; /* it was a polynomial after all */
  /* 2. Factor and solve for the residues. */
  pf_term terms[MAX_PF_TERMS];
  memset(terms, 0, sizeof terms);
  rat_t rest = rat_i(cst_i128_from_i64(1));
  int nt = partial_fractions(m, &proper, &den, var, terms, MAX_PF_TERMS,
                             &rest);
  if (nt < 0)
    return NULL; /* m->err already names why */
  if (pf_residues(m, &proper, &den, terms, nt, var, rest) != 0)
    return NULL;
  /* 3. Publish the poles as a domain restriction, the same way cancellation
   *    does: the decomposition is only valid where the denominator is not 0. */
  for (int i = 0; i < nt; i++) {
    if (!terms[i].lin)
      continue;
    char t[96];
    rat_text(terms[i].root, t, sizeof t);
    char cond[MAX_NAME + 80];
    snprintf(cond, sizeof cond, "%s != %s", m->vars[var], t);
    cond_note(m, cond);
  }
  /* 4. Integrate each term and add. */
  for (int i = 0; i < nt; i++) {
    node *piece = integrate_pf_term(m, &terms[i], var);
    if (!piece)
      return NULL;
    acc = acc ? bin_node(m, N_ADD, acc, piece) : piece;
    if (!acc)
      return NULL;
  }
  return acc;
}

/* The real cube root of a rational as a node.
 *
 * cbrt(-8) is -2 in the reals, but the evaluator refuses a negative base with
 * a fractional exponent (rightly, for even roots), so writing (-8)^(1/3)
 * would make the kernel's own answer unevaluable — a string it cannot check.
 * Pulling the sign out keeps the radicand positive and the result exact. */
static node *real_cbrt_node(cst_math_t *m, rat_t v) {
  int neg = rat_neg(v);
  rat_t mag = neg ? (rat_t){cst_i128_neg(v.n), v.d} : v;
  node *base = num_node(m, mag);
  node *third = bin_node(m, N_DIV, int_node(m, cst_i128_from_i64(1)), int_node(m, cst_i128_from_i64(3)));
  node *pw = node_new(m, N_POW);
  if (!base || !third || !pw)
    return NULL;
  pw->a = base;
  pw->b = third;
  pw->exp = -1;
  return neg ? un_node(m, N_NEG, pw) : pw;
}

/* Cardano, used only where the reals let it stay exact.
 *
 * x = t - b/(3a) turns ax^3 + bx^2 + cx + d into the depressed cubic
 * t^3 + p t + q, with
 *   p = (3ac - b^2) / (3a^2),  q = (2b^3 - 9abc + 27a^2 d) / (27a^3),
 * and the real root is t = u + v where
 *   u^3 = -q/2 + sqrt(D),  v^3 = -q/2 - sqrt(D),  D = q^2/4 + p^3/27.
 *
 * The whole question is what D is, and there are three answers:
 *
 *  - D > 0 and D is the square of a rational: u^3 and v^3 are rational, so
 *    `cbrt(u^3) + cbrt(v^3)` is an exact closed form in the notation the
 *    kernel already has. This is the only branch that answers.
 *  - D > 0 and D is not a rational square: the answer needs cbrt(A + sqrt(B)),
 *    a nested radical with no simplification rule here. Refused by name.
 *  - D < 0: casus irreducibilis. All three roots are real, and every radical
 *    expression for them passes through the complex cube roots of unity or an
 *    arccos. Refused by name, and not turned into decimals: a decimal here
 *    would be a different kind of answer, not a shorter one.
 *
 * One structural remark that makes the refusal trustworthy: if u and v were
 * both rational, uv = -p/3 would make t rational, and the rational-root
 * search above would already have deflated the cubic. So whatever leaves
 * through the D > 0 branch genuinely needs the cube roots — this path is not
 * stealing the easy cases, it only ever sees the ones that need it.
 */
static char *solve_cubic_cardano(cst_math_t *m, const upoly_t *poly, int var) {
  cst_buf_t b = {0};
  const char *v = m->vars[var];
  rat_t A = poly->c[3], B = poly->c[2], C = poly->c[1], D0 = poly->c[0];
  rat_t a2, a3, ac, b2, b3, abc, a2d, pp, qq, dq;
  rat_t i2 = rat_i(cst_i128_from_i64(2)), i3 = rat_i(cst_i128_from_i64(3)), i4 = rat_i(cst_i128_from_i64(4)), i9 = rat_i(cst_i128_from_i64(9)),
        i27 = rat_i(cst_i128_from_i64(27));
  if (rat_mul(A, A, &a2) != 0 || rat_mul(a2, A, &a3) != 0 ||
      rat_mul(A, C, &ac) != 0 || rat_mul(B, B, &b2) != 0 ||
      rat_mul(B, b2, &b3) != 0 || rat_mul(ac, B, &abc) != 0 ||
      rat_mul(a2, D0, &a2d) != 0)
    goto ovf;
  /* p = (3ac - b^2) / (3a^2) */
  {
    rat_t num, den;
    if (rat_mul(i3, ac, &num) != 0 || rat_sub(num, b2, &num) != 0 ||
        rat_mul(i3, a2, &den) != 0 || rat_div(num, den, &pp) != 0)
      goto ovf;
  }
  /* q = (2b^3 - 9abc + 27a^2 d) / (27a^3) */
  {
    rat_t num, den, t;
    if (rat_mul(i2, b3, &num) != 0 || rat_mul(i9, abc, &t) != 0 ||
        rat_sub(num, t, &num) != 0 || rat_mul(i27, a2d, &t) != 0 ||
        rat_add(num, t, &num) != 0 || rat_mul(i27, a3, &den) != 0 ||
        rat_div(num, den, &qq) != 0)
      goto ovf;
  }
  /* D = q^2/4 + p^3/27 */
  {
    rat_t q2, p2, p3;
    if (rat_mul(qq, qq, &q2) != 0 || rat_div(q2, i4, &q2) != 0 ||
        rat_mul(pp, pp, &p2) != 0 || rat_mul(p2, pp, &p3) != 0 ||
        rat_div(p3, i27, &p3) != 0 || rat_add(q2, p3, &dq) != 0)
      goto ovf;
  }
  if (rat_neg(dq)) {
    char dt[96], pt[96], qt[96];
    rat_text(dq, dt, sizeof dt);
    rat_text(pp, pt, sizeof pt);
    rat_text(qq, qt, sizeof qt);
    cst_buf_printf(&b,
                   "degree 3 in %s with no rational root: the depressed cubic "
                   "t^3 + (%s)*t + (%s) has q^2/4 + p^3/27 = %s < 0 — casus "
                   "irreducibilis. All three roots are real, but no real "
                   "radical expression for them exists: every one goes through "
                   "the complex cube roots of unity or an arccos, neither of "
                   "which this kernel has. Not attempted, and not approximated "
                   "— a decimal would be a different kind of answer.",
                   v, pt, qt, dt);
    return cst_buf_steal(&b);
  }
  if (rat_zero(dq)) {
    /* A zero discriminant means repeated roots, and with rational p and q
     * both of them are rational: 3q/p (simple) and -3q/(2p) (double). The
     * rational-root search normally gets here first; this is the honest
     * answer if it ever does not. */
    rat_t ts, td, ra, three_a, two_p;
    if (rat_zero(pp) || rat_mul(i3, qq, &ts) != 0 ||
        rat_div(ts, pp, &ts) != 0 || rat_mul(i2, pp, &two_p) != 0)
      goto ovf;
    td = ts; /* t = 3q/p, and the double root is -t = -3q/(2p) */
    td.n = cst_i128_neg(td.n);
    if (rat_mul(i3, A, &three_a) != 0 || rat_div(B, three_a, &ra) != 0)
      goto ovf;
    rat_t x1, x2;
    if (rat_sub(ts, ra, &x1) != 0 || rat_sub(td, ra, &x2) != 0)
      goto ovf;
    char t1[96], t2[96];
    rat_text(x1, t1, sizeof t1);
    rat_text(x2, t2, sizeof t2);
    cst_buf_printf(&b,
                   "%s = %s or %s (exact, cubic: q^2/4 + p^3/27 = 0, so the "
                   "repeated roots are rational)",
                   v, t1, t2);
    return cst_buf_steal(&b);
  }
  /* D > 0: exactly one real root. It is only nameable when D is a rational
   * square, which makes both radicands rational. */
  i128 sn = cst_i128_from_i64(0), sd = cst_i128_from_i64(0);
  int square = cst_i128_cmp(dq.d, cst_i128_from_i64(0)) > 0 && i128_sqrt(dq.n, &sn) == 0 && cst_i128_eq(cst_i128_mul_expr(sn, sn), dq.n) &&
               i128_sqrt(dq.d, &sd) == 0 && cst_i128_eq(cst_i128_mul_expr(sd, sd), dq.d);
  if (!square) {
    char dt[96], pt[96], qt[96];
    rat_text(dq, dt, sizeof dt);
    rat_text(pp, pt, sizeof pt);
    rat_text(qq, qt, sizeof qt);
    cst_buf_printf(&b,
                   "degree 3 in %s with no rational root: the depressed cubic "
                   "t^3 + (%s)*t + (%s) has exactly one real root, and Cardano "
                   "writes it as cbrt(-q/2 + sqrt(D)) + cbrt(-q/2 - sqrt(D)) "
                   "with D = q^2/4 + p^3/27 = %s. That D is not the square of "
                   "a rational, so the answer is a nested radical — a cube "
                   "root of a sum that itself contains a square root — and "
                   "this kernel has no rule for those. Not attempted, and not "
                   "replaced by a decimal.",
                   v, pt, qt, dt);
    return cst_buf_steal(&b);
  }
  rat_t s = {sn, sd}, half_q, U, V, uv;
  rat_norm(&s, sn, sd);
  if (rat_div(qq, i2, &half_q) != 0)
    goto ovf;
  half_q.n = cst_i128_neg(half_q.n); /* -q/2 */
  if (rat_add(half_q, s, &U) != 0 || rat_sub(half_q, s, &V) != 0)
    goto ovf;
  /* The identity that makes t = u + v a root, checked exactly: u^3 + v^3 = -q
   * and (u*v)^3 = -p^3/27, i.e. U + V = -q and U*V = -p^3/27 since u^3 = U and
   * v^3 = V. Both are rational statements about U and V, so this is a proof
   * for the algebra, not a sample. (Writing (U*V)^3 here instead of U*V was
   * the first version and it rejected x^3 - 6x - 6, whose correct u,v are
   * cbrt(4) and cbrt(2) with U*V = 8 = -p^3/27. The check was wrong, not the
   * formula — which is exactly what a check is for.) */
  {
    rat_t p2, p3, prod, sum;
    int ok = 1;
    if (rat_mul(pp, pp, &p2) != 0 || rat_mul(p2, pp, &p3) != 0 ||
        rat_div(p3, i27, &prod) != 0 || rat_mul(U, V, &uv) != 0 ||
        rat_add(U, V, &sum) != 0)
      goto ovf;
    prod.n = cst_i128_neg(prod.n); /* -p^3/27 */
    rat_t nq = qq;
    nq.n = cst_i128_neg(nq.n);
    if (!cst_i128_eq(uv.n, prod.n) || !cst_i128_eq(uv.d, prod.d) || !cst_i128_eq(sum.n, nq.n) || !cst_i128_eq(sum.d, nq.d))
      ok = 0;
    if (!ok) {
      cst_buf_printf(&b,
                     "internal check failed: u^3 + v^3 = -q or (uv)^3 = -p^3/27 "
                     "did not come out exactly, so the Cardano root is not "
                     "trusted and is not reported.\n");
      return cst_buf_steal(&b);
    }
  }
  node *xnode = NULL;
  {
    node *u = real_cbrt_node(m, U);
    node *w = real_cbrt_node(m, V);
    /* A zero radicand is a zero term, not `0^(1/3)`: x^3 = 2 has p = 0, so one
     * of u,v vanishes and printing it would answer with noise. */
    node *sum = rat_zero(U) ? w : rat_zero(V) ? u : bin_node(m, N_ADD, u, w);
    rat_t three_a, shift;
    if (!u || !w || !sum || rat_mul(i3, A, &three_a) != 0 ||
        rat_div(B, three_a, &shift) != 0)
      return NULL;
    xnode = bin_node(m, N_ADD, sum, un_node(m, N_NEG, num_node(m, shift)));
  }
  char *txt = xnode ? canon_text(m, xnode) : NULL;
  if (!txt) {
    cst_buf_printf(&b,
                   "degree 3 in %s: Cardano produced a root, but its canonical "
                   "form could not be built (%s), so it is not reported.\n",
                   v, m->err[0] ? m->err : "unknown reason");
    return cst_buf_steal(&b);
  }
  /* The exact identity above is the proof; this is the coding guard — a sign
   * or shift slip would show up here as a residual that is not zero. */
  {
    node *fnode = up_to_node(m, poly, var);
    env_t env;
    memset(&env, 0, sizeof env);
    long double xv = fnode ? eval_node(m, xnode, &env) : NAN;
    int bad = !fnode || env.domain || isnan((double)xv) || isinf((double)xv);
    if (!bad) {
      env.set[var] = 1;
      env.val[var] = xv;
      long double res = eval_node(m, fnode, &env);
      long double sc = 1 + fabsl(xv) * fabsl(xv) * fabsl(xv);
      bad = env.domain || isnan((double)res) || fabsl(res) > 1e-9L * sc;
    }
    if (bad) {
      free(txt);
      cst_buf_printf(&b,
                     "degree 3 in %s: Cardano produced a root whose numeric "
                     "residual is not zero, so this kernel's own answer failed "
                     "its check and is withheld rather than printed.\n",
                     v);
      return cst_buf_steal(&b);
    }
  }
  cst_buf_printf(&b, "%s = %s (exact, cubic via Cardano)", v, txt);
  char ut[96], vt[96], pt[96], qt[96];
  rat_text(U, ut, sizeof ut);
  rat_text(V, vt, sizeof vt);
  rat_text(pp, pt, sizeof pt);
  rat_text(qq, qt, sizeof qt);
  cst_buf_printf(&b,
                 "\nnote: with t = %s + b/(3a) the equation is t^3 + (%s)*t + "
                 "(%s); u^3 = %s and v^3 = %s are rational, so the root is "
                 "u + v shifted back",
                 v, pt, qt, ut, vt);
  cst_buf_printf(&b,
                 "\ncheck: u^3 + v^3 = -q and (u*v)^3 = -p^3/27 hold exactly "
                 "in rational arithmetic, which forces t = u + v to satisfy "
                 "t^3 + p*t + q = 0");
  free(txt);
  return cst_buf_steal(&b);
ovf:
  cst_buf_printf(&b,
                 "degree 3 in %s: the Cardano coefficients overflowed exact "
                 "arithmetic; refused rather than approximated.\n",
                 v);
  return cst_buf_steal(&b);
}

/* Antiderivative of a cubic that factors over the rationals, else refuse. */
static char *solve_cubic(cst_math_t *m, const upoly_t *p, int var) {
  rat_t roots[MAX_RATIONAL_ROOTS];
  /* Scale to a monic polynomial before anything else: dividing through by the
   * leading coefficient cannot change the roots, and it makes both the
   * rational-root search and Cardano independent of how the caller happened
   * to write the equation. Without this, 1000000x^3 - 6000000x - 6000000 —
   * the same equation as x^3 - 6x - 6, written with a rescaled leading
   * coefficient — was refused as "search space too large", which is a false
   * refusal: the shape is identical and the answer is identical. */
  upoly_t monic = *p;
  if (p->deg >= 0 && !rat_zero(p->c[p->deg]) && !rat_one(p->c[p->deg])) {
    rat_t lead = p->c[p->deg];
    rat_t inv;
    if (rat_div(rat_i(cst_i128_from_i64(1)), lead, &inv) != 0) {
      cst_buf_t o = {0};
      cst_buf_printf(&o, "degree 3 in %s: the leading coefficient is not "
                         "invertible in exact arithmetic\n", m->vars[var]);
      return cst_buf_steal(&o);
    }
    for (int i = 0; i <= p->deg; i++)
      if (rat_mul(p->c[i], inv, &monic.c[i]) != 0) {
        cst_buf_t o = {0};
        cst_buf_printf(&o, "degree 3 in %s: normalising the leading "
                           "coefficient overflowed exact arithmetic\n",
                       m->vars[var]);
        return cst_buf_steal(&o);
      }
    up_trim(&monic);
    p = &monic;
  }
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
    /* No rational root, so nothing can be deflated: this is the one case
     * Cardano is actually for. */
    return solve_cubic_cardano(m, p, var);
  }
  /* Deflate by each root and report what is left. */
  upoly_t cur = *p;
  rat_t found[MAX_RATIONAL_ROOTS];
  int nf = 0;
  for (int i = 0; i < nr && cur.deg >= 1; i++) {
    upoly_t factor;
    up_init(&factor);
    rat_t neg = roots[i];
    neg.n = cst_i128_neg(neg.n);
    factor.c[0] = neg;
    factor.c[1] = rat_i(cst_i128_from_i64(1));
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
    last.n = cst_i128_neg(last.n);
    found[nf++] = last;
  } else if (cur.deg == 2) {
    rat_t a = cur.c[2], bq = cur.c[1], c0 = cur.c[0];
    rat_t b2, four_ac, disc;
    if (rat_mul(bq, bq, &b2) != 0 || rat_mul(a, c0, &four_ac) != 0 ||
        rat_mul(four_ac, rat_i(cst_i128_from_i64(4)), &four_ac) != 0 ||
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
    i128 sn = cst_i128_from_i64(0), sd = cst_i128_from_i64(0);
    int perfect = !rat_neg(disc) && i128_sqrt(disc.n, &sn) == 0 &&
                  i128_sqrt(disc.d, &sd) == 0 && cst_i128_eq(cst_i128_mul_expr(sn, sn), disc.n) &&
                  cst_i128_eq(cst_i128_mul_expr(sd, sd), disc.d);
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
    if (rat_mul(a, rat_i(cst_i128_from_i64(2)), &two_a) != 0 ||
        rat_div(bq, two_a, &mid) != 0) {
      cst_buf_printf(&b, "coefficient overflow in the remaining quadratic\n");
      return cst_buf_steal(&b);
    }
    mid.n = cst_i128_neg(mid.n);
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
