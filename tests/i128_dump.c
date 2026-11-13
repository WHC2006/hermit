/* Equivalence test for the software 128-bit integers.
 *
 * The point: src/cst_i128.c only runs on targets without __int128 (a 32-bit
 * guest in v86), which is exactly where a wrong answer cannot be noticed by
 * compiling. So build *two* translations of the same source on a host that
 * does have __int128 -- once natively, once with CST_FORCE_SOFT128 -- and
 * check that every operation agrees on the same random vectors, including the
 * overflow verdicts.
 *
 * That is stronger than testing the software path against hand-written
 * expectations: the native type is the specification, so the comparison
 * covers cases nobody thought to write down.
 *
 * Build: see the i128_equiv target in the Makefile.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cst_i128.h"

#if !CST_I128_NATIVE

/* The software build. Print each result as hex so the two binaries can be
 * diffed without agreeing on a struct layout. */

static void put128(cst_i128 v) {
  printf("%016llx%016llx", (unsigned long long)v.hi, (unsigned long long)v.lo);
}

static void rd128(cst_i128 *v) {
  unsigned long long hi, lo;
  if (scanf("%16llx%16llx", &hi, &lo) != 2) {
    fprintf(stderr, "i128-soft: short input\n");
    exit(2);
  }
  v->hi = hi;
  v->lo = lo;
}

int main(void) {
  char op[8];
  while (scanf("%7s", op) == 1) {
    cst_i128 a, b, out = {0, 0};
    rd128(&a);
    rd128(&b);

    if (!strcmp(op, "add")) {
      printf("%d ", cst_i128_add(a, b, &out));
      put128(out);
      printf("\n");
    } else if (!strcmp(op, "sub")) {
      printf("%d ", cst_i128_sub(a, b, &out));
      put128(out);
      printf("\n");
    } else if (!strcmp(op, "mul")) {
      printf("%d ", cst_i128_mul(a, b, &out));
      put128(out);
      printf("\n");
    } else if (!strcmp(op, "divmod")) {
      /* Zeroed so a failed call prints a defined value rather than whatever
       * was on the stack; the reference side does the same. */
      cst_i128 q = {0, 0}, r = {0, 0};
      int rc = cst_i128_divmod(a, b, &q, &r);
      printf("%d ", rc);
      put128(q);
      printf(" ");
      put128(r);
      printf("\n");
    } else if (!strcmp(op, "cmp")) {
      printf("%d\n", cst_i128_cmp(a, b));
    } else if (!strcmp(op, "neg")) {
      put128(cst_i128_neg(a));
      printf("\n");
    } else if (!strcmp(op, "abs")) {
      put128(cst_i128_abs(a));
      printf("\n");
    } else {
      fprintf(stderr, "i128-soft: bad op %s\n", op);
      return 2;
    }
  }
  return 0;
}

#else

/* The reference build, using the compiler's own 128-bit type. */

typedef __int128 ref_i128;
typedef unsigned __int128 ref_u128;

static void put128(ref_i128 v) {
  printf("%016llx%016llx", (unsigned long long)((ref_u128)v >> 64),
         (unsigned long long)(ref_u128)v);
}

static void rd128(ref_i128 *v) {
  unsigned long long hi, lo;
  if (scanf("%16llx%16llx", &hi, &lo) != 2) {
    fprintf(stderr, "i128-ref: short input\n");
    exit(2);
  }
  *v = ((ref_i128)(ref_u128)hi << 64) | (ref_i128)(ref_u128)lo;
}

/* Overflow verdicts must match the software implementation, so they are
 * computed the same way the C standard defines them for signed types. */
static int ref_add(ref_i128 a, ref_i128 b, ref_i128 *out) {
  ref_i128 r;
  if (__builtin_add_overflow(a, b, &r))
    return -1;
  *out = r;
  return 0;
}

static int ref_sub(ref_i128 a, ref_i128 b, ref_i128 *out) {
  ref_i128 r;
  if (__builtin_sub_overflow(a, b, &r))
    return -1;
  *out = r;
  return 0;
}

static int ref_mul(ref_i128 a, ref_i128 b, ref_i128 *out) {
  ref_i128 r;
  if (__builtin_mul_overflow(a, b, &r))
    return -1;
  *out = r;
  return 0;
}

static int ref_divmod(ref_i128 a, ref_i128 b, ref_i128 *q, ref_i128 *r) {
  *q = 0;
  *r = 0;
  if (b == 0)
    return -1;
  /* INT128_MIN / -1 has no representable quotient: |INT128_MIN| is 2^127,
   * which the signed type cannot hold. Report it like any other overflow
   * instead of letting the unsigned round trip below produce INT128_MIN. */
  ref_u128 ua0 = a < 0 ? -(ref_u128)a : (ref_u128)a;
  if (a < 0 && b == -1 && ua0 == ((ref_u128)1 << 127))
    return -1;
  /* Compute in unsigned space so the only overflow case is handled explicitly
   * rather than trapping. */
  ref_u128 ua = a < 0 ? -(ref_u128)a : (ref_u128)a;
  ref_u128 ub = b < 0 ? -(ref_u128)b : (ref_u128)b;
  ref_u128 uq = ua / ub, ur = ua % ub;
  int neg_q = (a < 0) != (b < 0);
  *q = neg_q ? -(ref_i128)uq : (ref_i128)uq;
  *r = a < 0 ? -(ref_i128)ur : (ref_i128)ur;
  return 0;
}

int main(void) {
  char op[8];
  while (scanf("%7s", op) == 1) {
    ref_i128 a, b, out = 0;
    rd128(&a);
    rd128(&b);

    if (!strcmp(op, "add")) {
      printf("%d ", ref_add(a, b, &out));
      put128(out);
      printf("\n");
    } else if (!strcmp(op, "sub")) {
      printf("%d ", ref_sub(a, b, &out));
      put128(out);
      printf("\n");
    } else if (!strcmp(op, "mul")) {
      printf("%d ", ref_mul(a, b, &out));
      put128(out);
      printf("\n");
    } else if (!strcmp(op, "divmod")) {
      ref_i128 q, r;
      int rc = ref_divmod(a, b, &q, &r);
      printf("%d ", rc);
      put128(q);
      printf(" ");
      put128(r);
      printf("\n");
    } else if (!strcmp(op, "cmp")) {
      printf("%d\n", a < b ? -1 : (a > b ? 1 : 0));
    } else if (!strcmp(op, "neg")) {
      put128(-a);
      printf("\n");
    } else if (!strcmp(op, "abs")) {
      put128(a < 0 ? -a : a);
      printf("\n");
    } else {
      fprintf(stderr, "i128-ref: bad op %s\n", op);
      return 2;
    }
  }
  return 0;
}

#endif
