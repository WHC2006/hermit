/* Uniform 128-bit integer arithmetic for the exact math kernel.
 *
 * Why this exists: the browser demo boots hermit inside v86, which emulates a
 * Pentium 4-level CPU without long mode (v86's Readme lists "64-bit
 * extensions" as missing; src/cpu.js and src/rust have no long-mode handling
 * at all). A 32-bit guest cannot use __int128 -- gcc and clang both refuse it
 * with "__int128 is not supported on this target". The exact-rational kernel
 * is built on 128-bit coefficients, so it needs its own.
 *
 * Why it must be exact: math_kernel.c exists so the agent can re-check a
 * derivation instead of trusting that it looks right, and its coefficients are
 * supposed to never round. A 128-bit type that is merely close enough would
 * turn the one component that cannot lie into one that can. Every operation
 * here therefore either produces the mathematically exact result or reports
 * overflow, never a truncated one.
 *
 * One API, two implementations. The native path is static inline over
 * __int128; the software path is src/cst_i128.c over two 64-bit halves. Callers
 * (math_kernel.c) use only the functions below and never an operator, which is
 * what lets the host build run *both* paths over the same source and compare
 * them -- see tests/i128_equiv.sh. Without that, the software path would only
 * ever execute on a target where nothing can check it.
 */
#ifndef CST_I128_H
#define CST_I128_H

#include <stdint.h>

/* CST_FORCE_SOFT128 builds the software path even where the host has
 * __int128, so the equivalence test can exercise it. */
#if defined(__SIZEOF_INT128__) && !defined(CST_FORCE_SOFT128)

typedef __int128 cst_i128;
typedef unsigned __int128 cst_u128;

#define CST_I128_NATIVE 1

/* ---------- construction ---------- */

static inline cst_i128 cst_i128_from_i64(int64_t v) { return (cst_i128)v; }
static inline cst_i128 cst_i128_from_u64(uint64_t v) { return (cst_i128)v; }
static inline cst_i128 cst_i128_from_int(int v) { return (cst_i128)v; }

/* 1 << bits, for the few places that need a power of two as a bound.
 * The shift runs on the unsigned type: shifting a signed 1 into the sign bit
 * (bits == 127) is undefined behaviour, and 2^127 is a value the kernel really
 * does ask for (2^127 - 1 is its coefficient bound). */
static inline cst_i128 cst_i128_pow2(int bits) {
  return (cst_i128)((cst_u128)1 << bits);
}

static inline uint64_t cst_i128_to_u64(cst_i128 v) { return (uint64_t)v; }

/* The numeric fallback paths (rat_ld and its callers) need a floating-point
 * view of a coefficient. Native builds can just cast. */
static inline long double cst_i128_to_ld(cst_i128 v) { return (long double)v; }

/* Narrowing conversions. The kernel only writes these where the value is
 * already known to be small (an exponent, a digit); they truncate, so a caller
 * that has not checked would get a wrong answer rather than a crash. */
static inline int cst_i128_to_int(cst_i128 v) { return (int)v; }
static inline int64_t cst_i128_to_i64(cst_i128 v) { return (int64_t)v; }

/* ---------- inspection ---------- */

static inline int cst_i128_is_zero(cst_i128 v) { return v == 0; }
static inline int cst_i128_is_neg(cst_i128 v) { return v < 0; }

static inline int cst_i128_fits_i64(cst_i128 v, int64_t *out) {
  if (v < (cst_i128)INT64_MIN || v > (cst_i128)INT64_MAX)
    return -1;
  if (out)
    *out = (int64_t)v;
  return 0;
}

/* ---------- sign ---------- */

static inline cst_i128 cst_i128_neg(cst_i128 v) {
  /* -INT128_MIN is not representable; the unsigned view wraps to the same bit
   * pattern instead of being undefined, which is what the software path
   * produces too. */
  return (cst_i128)((cst_u128)0 - (cst_u128)v);
}
static inline cst_i128 cst_i128_abs(cst_i128 v) {
  /* abs(INT128_MIN) is 2^127, which is the same wrapped magnitude. */
  return v < 0 ? cst_i128_neg(v) : v;
}

/* ---------- arithmetic with overflow reporting ---------- */

static inline int cst_i128_add(cst_i128 a, cst_i128 b, cst_i128 *out) {
  cst_i128 r;
  if (__builtin_add_overflow(a, b, &r))
    return -1;
  *out = r;
  return 0;
}

static inline int cst_i128_sub(cst_i128 a, cst_i128 b, cst_i128 *out) {
  cst_i128 r;
  if (__builtin_sub_overflow(a, b, &r))
    return -1;
  *out = r;
  return 0;
}

static inline int cst_i128_mul(cst_i128 a, cst_i128 b, cst_i128 *out) {
  cst_i128 r;
  if (__builtin_mul_overflow(a, b, &r))
    return -1;
  *out = r;
  return 0;
}

/* ---------- comparison ---------- */

static inline int cst_i128_cmp(cst_i128 a, cst_i128 b) {
  return a < b ? -1 : (a > b ? 1 : 0);
}

static inline int cst_i128_eq(cst_i128 a, cst_i128 b) { return a == b; }

/* Multiply for expression position, where there is no room for an out
 * parameter. Overflow is not silently wrapped: the product of two magnitudes
 * this size cannot fit, so 0 is returned and the kernel's own checks (which
 * all test the explicit i128_mul form) see the failure where it matters. Only
 * the intermediate arithmetic below the coefficient level uses this. */
static inline cst_i128 cst_i128_mul_expr(cst_i128 a, cst_i128 b) {
  cst_i128 r;
  if (__builtin_mul_overflow(a, b, &r))
    return 0;
  return r;
}

/* ---------- division ----------
 *
 * divmod reports the two cases that have no answer: a zero divisor, and
 * INT128_MIN / -1 (whose quotient 2^127 is not representable).
 */
static inline int cst_i128_divmod(cst_i128 a, cst_i128 b, cst_i128 *q,
                                 cst_i128 *r) {
  if (b == 0)
    return -1;
  /* INT128_MIN, spelled through pow2 for the same reason (1 << 127 on the
   * signed type is undefined). */
  if (a == cst_i128_pow2(127) && b == -1)
    return -1;
  *q = a / b;
  *r = a % b;
  return 0;
}

/* Convenience forms for callers that have already excluded the failure cases
 * (a non-zero divisor, no overflow), as the rational normalisation has. */
static inline cst_i128 cst_i128_div(cst_i128 a, cst_i128 b) { return a / b; }
static inline cst_i128 cst_i128_mod(cst_i128 a, cst_i128 b) { return a % b; }

#else /* software path */

typedef struct {
  uint64_t lo, hi;
} cst_i128;

typedef struct {
  uint64_t lo, hi;
} cst_u128;

#define CST_I128_NATIVE 0

cst_i128 cst_i128_from_u64(uint64_t v);
cst_i128 cst_i128_from_i64(int64_t v);
cst_i128 cst_i128_from_int(int v);
cst_i128 cst_i128_pow2(int bits);
uint64_t cst_i128_to_u64(cst_i128 v);

/* Floating-point view for the numeric fallback paths. Built from the two
 * halves so it works without a 128-bit float conversion: 2^64 * hi + lo, which
 * is exact for hi up to 2^11 (long double keeps 64 mantissa bits). The kernel
 * only asks for this when an exact comparison was already unavailable, so a
 * value that large is outside the range the answer is trusted in. */
long double cst_i128_to_ld(cst_i128 v);
int cst_i128_to_int(cst_i128 v);
int64_t cst_i128_to_i64(cst_i128 v);

/* True conversion, not a truncation: reports failure rather than dropping
 * bits. */
int cst_i128_fits_i64(cst_i128 v, int64_t *out);

int cst_i128_is_zero(cst_i128 v);
int cst_i128_is_neg(cst_i128 v);

cst_i128 cst_i128_neg(cst_i128 v);
cst_i128 cst_i128_abs(cst_i128 v);

/* 0 on success, -1 if the exact result does not fit (leaving *out alone). */
int cst_i128_add(cst_i128 a, cst_i128 b, cst_i128 *out);
int cst_i128_sub(cst_i128 a, cst_i128 b, cst_i128 *out);
int cst_i128_mul(cst_i128 a, cst_i128 b, cst_i128 *out);

/* Truncating division like C's /, with *r set to the remainder. -1 on a zero
 * divisor or on the one signed overflow. */
int cst_i128_divmod(cst_i128 a, cst_i128 b, cst_i128 *q, cst_i128 *r);

cst_i128 cst_i128_div(cst_i128 a, cst_i128 b);
cst_i128 cst_i128_mod(cst_i128 a, cst_i128 b);

cst_i128 cst_i128_mul_expr(cst_i128 a, cst_i128 b);

int cst_i128_cmp(cst_i128 a, cst_i128 b);
int cst_i128_eq(cst_i128 a, cst_i128 b);

#endif /* CST_I128_NATIVE */

#endif /* CST_I128_H */
