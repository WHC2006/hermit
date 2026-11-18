/* Presentation: MathML out of the same tree.
 *
 * Included by math_kernel.c after the printers and canon_best(), so it can use
 * them. A third printer over the AST, not a second grammar: the formula is
 * whatever the kernel parsed and canonicalised, and this only decides how it
 * is written for a browser.
 *
 * MathML rather than a LaTeX-plus-script renderer, for three reasons that are
 * properties of this project and not tastes: a browser typesets it natively
 * (no script tag, so the "no script, safe to open anywhere" promise of the
 * generated document holds), it needs no font download (the page stays one
 * file that works offline with no request to anywhere), and it costs a few
 * hundred bytes per formula instead of three quarters of a megabyte of
 * embedded renderer.
 *
 * Every text node here comes from a parsed tree — variable names are
 * [A-Za-z0-9_]+ (see the lexer) and numbers are decimal digits — so nothing
 * reaching the markup needs escaping.
 */

static void print_mathml(cst_math_t *m, node *n, cst_buf_t *b);

/* A sum is a left-nested spine; MathML wants the operands side by side in one
 * <mrow>, or every level costs a nesting level and the operator spacing that
 * goes with it. */
static void ml_add_spine(cst_math_t *m, node *n, cst_buf_t *b) {
  if (n->kind == N_ADD) {
    ml_add_spine(m, n->a, b);
    if (n->b && n->b->kind == N_NEG) {
      cst_buf_puts(b, "<mo>&#x2212;</mo>"); /* minus sign, not a hyphen */
      print_mathml(m, n->b->a, b);
    } else {
      cst_buf_puts(b, "<mo>+</mo>");
      print_mathml(m, n->b, b);
    }
    return;
  }
  print_mathml(m, n, b);
}

static void ml_mul_spine(cst_math_t *m, node *n, cst_buf_t *b) {
  if (n->kind == N_MUL) {
    ml_mul_spine(m, n->a, b);
    /* "2x" and "2 sin(x)" read as written: only a non-number factor before
     * the next one makes the multiplication visible */
    if (n->a->kind != N_NUM)
      cst_buf_puts(b, "<mo>&#x22C5;</mo>");
    print_mathml(m, n->b, b);
    return;
  }
  print_mathml(m, n, b);
}

/* A power base must be one element: a sum, product or negation is wrapped. */
static void ml_base(cst_math_t *m, node *n, cst_buf_t *b) {
  if (!n) {
    cst_buf_puts(b, "<mi>?</mi>");
    return;
  }
  int compound = n->kind == N_ADD || n->kind == N_MUL || n->kind == N_NEG;
  if (compound)
    cst_buf_puts(b, "<mrow>");
  print_mathml(m, n, b);
  if (compound)
    cst_buf_puts(b, "</mrow>");
}

/* The function names MathML has no element for. F_SQRT, F_ABS and F_EXP are
 * written structurally below and never look this up; those three slots stay
 * empty on purpose. */
static const char *FN_ML_NAME[F_COUNT] = {"sin", "cos",   "tan", "arcsin",
                                          "acos", "atan", "sqrt", "exp",
                                          "ln",  "abs"};

static void print_mathml(cst_math_t *m, node *n, cst_buf_t *b) {
  if (!n) {
    cst_buf_puts(b, "<mi>?</mi>");
    return;
  }
  switch (n->kind) {
  case N_NUM: {
    char nb[48], db[48];
    int neg = cst_i128_is_neg(n->num.n);
    i128_text(neg ? cst_i128_neg(n->num.n) : n->num.n, nb, sizeof nb);
    if (neg)
      cst_buf_puts(b, "<mo>&#x2212;</mo>");
    if (cst_i128_eq(n->num.d, cst_i128_from_i64(1))) {
      cst_buf_printf(b, "<mn>%s</mn>", nb);
      return;
    }
    i128_text(n->num.d, db, sizeof db);
    cst_buf_printf(b, "<mfrac><mn>%s</mn><mn>%s</mn></mfrac>", nb, db);
    return;
  }
  case N_VAR: {
    const char *name =
        n->var >= 0 && n->var < m->nvars ? m->vars[n->var] : "?";
    /* one identifier, not a product of letters: x_1 stays one <mi> */
    cst_buf_printf(b, "<mi>%s</mi>", name);
    return;
  }
  case N_FUNC:
    if (n->fn == F_PI) {
      cst_buf_puts(b, "<mi>&#x3C0;</mi>");
      return;
    }
    if (n->fn == F_E) {
      cst_buf_puts(b, "<mi>e</mi>");
      return;
    }
    if (n->fn == F_EXP) { /* e^{...} */
      cst_buf_puts(b, "<msup><mi>e</mi>");
      ml_base(m, n->a, b);
      cst_buf_puts(b, "</msup>");
      return;
    }
    if (n->fn == F_SQRT) {
      cst_buf_puts(b, "<msqrt>");
      print_mathml(m, n->a, b);
      cst_buf_puts(b, "</msqrt>");
      return;
    }
    if (n->fn == F_ABS) {
      cst_buf_puts(b, "<mrow><mo>|</mo>");
      print_mathml(m, n->a, b);
      cst_buf_puts(b, "<mo>|</mo></mrow>");
      return;
    }
    cst_buf_printf(b,
                   "<mi>%s</mi><mo>&#x2061;</mo><mrow><mo>(</mo>",
                   FN_ML_NAME[n->fn]);
    print_mathml(m, n->a, b);
    cst_buf_puts(b, "<mo>)</mo></mrow>");
    return;
  case N_NEG:
    cst_buf_puts(b, "<mrow><mo>&#x2212;</mo>");
    print_mathml(m, n->a, b);
    cst_buf_puts(b, "</mrow>");
    return;
  case N_ADD:
    cst_buf_puts(b, "<mrow>");
    ml_add_spine(m, n, b);
    cst_buf_puts(b, "</mrow>");
    return;
  case N_MUL:
    cst_buf_puts(b, "<mrow>");
    ml_mul_spine(m, n, b);
    cst_buf_puts(b, "</mrow>");
    return;
  case N_DIV:
    cst_buf_puts(b, "<mfrac>");
    print_mathml(m, n->a, b);
    print_mathml(m, n->b, b);
    cst_buf_puts(b, "</mfrac>");
    return;
  case N_MOD:
    cst_buf_puts(b, "<mrow>");
    print_mathml(m, n->a, b);
    cst_buf_puts(b, "<mo>mod</mo>");
    print_mathml(m, n->b, b);
    cst_buf_puts(b, "</mrow>");
    return;
  case N_POW:
    cst_buf_puts(b, "<msup>");
    ml_base(m, n->a, b);
    if (n->exp >= 0)
      cst_buf_printf(b, "<mn>%d</mn>", n->exp);
    else
      ml_base(m, n->b, b);
    cst_buf_puts(b, "</msup>");
    return;
  }
  cst_buf_puts(b, "<mi>?</mi>");
}

char *cst_math_to_mathml(cst_math_t *m, const char *expr, int display) {
  m->err[0] = 0;
  m->cond[0] = 0;
  node *n = parse_all(m, expr);
  if (!n)
    return NULL;
  /* the same choice of form the text printer makes, so a document and the
   * transcript never disagree about what the expression is */
  node *c = canon_best(m, n);
  cst_buf_t b = {0};
  cst_buf_puts(&b, "<math xmlns=\"http://www.w3.org/1998/Math/MathML\"");
  if (display)
    cst_buf_puts(&b, " display=\"block\"");
  cst_buf_puts(&b, ">");
  print_mathml(m, c ? c : n, &b);
  cst_buf_puts(&b, "</math>");
  return cst_buf_steal(&b);
}
