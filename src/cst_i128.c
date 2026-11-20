/* Software 128-bit integer arithmetic. See cst_i128.h for why this exists and
 * why it must be exact rather than approximate.
 *
 * The whole file works on magnitudes and applies a sign at the edges, so there
 * is exactly one place where signedness can go wrong instead of one per
 * operation. Two 64-bit halves, low word first; 64-bit adds, shifts and
 * compares are the compiler's job on any target.
 *
 * The one hard operation is division. A 32-bit target has no 128/64 divide
 * instruction (x86's DIV tops out at 64/32), so there is nothing to delegate
 * to: i128_divmod does it the way pencil and paper does, one bit at a time.
 * That is slow but the exact kernel calls it a handful of times per expression,
 * not in a loop over a million samples, and a wrong answer here would be worse
 * than a slow one.
 */

#include "cst_i128.h"

#if !CST_I128_NATIVE

/* ---------- construction and inspection ---------- */

cst_i128 cst_i128_from_u64(uint64_t v) {
  cst_i128 r;
  r.lo = v;
  r.hi = 0;
  return r;
}

cst_i128 cst_i128_from_u32(uint32_t v) {
  cst_i128 r;
  r.lo = v;
  r.hi = 0;
  return r;
}

cst_i128 cst_i128_from_int(int v) {
  return cst_i128_from_i64((int64_t)v);
}

cst_i128 cst_i128_pow2(int bits) {
  /* 1 << bits for 0 <= bits < 128; callers use it for bounds like 2^127-1. */
  cst_i128 r = {0, 0};
  if (bits < 64)
    r.lo = (uint64_t)1 << bits;
  else
    r.hi = (uint64_t)1 << (bits - 64);
  return r;
}

/* Convenience forms for callers that have already excluded the failure cases.
 * math_kernel's gcd calls these with a non-zero divisor it has just checked, so
 * a failure here would mean the check was wrong, not that the input was bad;
 * returning a defined zero keeps the kernel from manufacturing garbage the way
 * an unhandled trap would. */
cst_i128 cst_i128_div(cst_i128 a, cst_i128 b) {
  cst_i128 q, r;
  if (cst_i128_divmod(a, b, &q, &r) != 0) {
    /* No errno and no exceptions in the kernel; the only honest thing left is
     * a defined result, and a zero quotient is easier to notice downstream
     * than garbage. Well-formed callers never get here. */
    cst_i128 z = {0, 0};
    return z;
  }
  return q;
}

cst_i128 cst_i128_mod(cst_i128 a, cst_i128 b) {
  cst_i128 q, r;
  if (cst_i128_divmod(a, b, &q, &r) != 0) {
    cst_i128 z = {0, 0};
    return z;
  }
  return r;
}

cst_i128 cst_i128_from_i64(int64_t v) {
  cst_i128 r;
  r.lo = (uint64_t)v;
  /* Arithmetic shift: negative values sign-extend into the high word. */
  r.hi = v < 0 ? ~(uint64_t)0 : 0;
  return r;
}

uint64_t cst_i128_to_u64(cst_i128 v) { return v.lo; }

int cst_i128_to_int(cst_i128 v) { return (int)v.lo; }

int64_t cst_i128_to_i64(cst_i128 v) { return (int64_t)v.lo; }

long double cst_i128_to_ld(cst_i128 v) {
  /* Convert the magnitude, then apply the sign. Doing it the other way round is
   * wrong for negatives: their halves are two's complement, so casting v.hi
   * straight to long double reads the sign-extension (~0) as a giant positive
   * number. That silently turned -1/2 into something near -2^64, which broke
   * the integration verifier (it re-differentiates and compares numerically)
   * while every exact integer path still looked fine. */
  const long double two64 = 18446744073709551616.0L;
  const int neg = cst_i128_is_neg(v);
  const cst_i128 m = neg ? cst_i128_neg(v) : v;
  const long double mag = (long double)m.hi * two64 + (long double)m.lo;
  return neg ? -mag : mag;
}

int cst_i128_fits_i64(cst_i128 v, int64_t *out) {
  /* Either the high word is all zeros and the sign bit of lo is clear, or the
   * high word is all ones and the sign bit of lo is set. Anything else has
   * significant bits above bit 63 and does not fit. */
  const int hi_zero = v.hi == 0;
  const int hi_ones = v.hi == ~(uint64_t)0;
  const int lo_neg = (v.lo >> 63) != 0;
  if (!((hi_zero && !lo_neg) || (hi_ones && lo_neg)))
    return -1;
  if (out)
    *out = (int64_t)v.lo;
  return 0;
}

int cst_i128_is_zero(cst_i128 v) { return v.lo == 0 && v.hi == 0; }

int cst_i128_is_neg(cst_i128 v) { return (v.hi >> 63) != 0; }

cst_i128 cst_i128_neg(cst_i128 v) {
  /* Two's complement: invert and add one. */
  cst_i128 r;
  r.lo = ~v.lo;
  r.hi = ~v.hi;
  r.lo += 1;
  if (r.lo == 0)
    r.hi += 1;
  return r;
}

cst_i128 cst_i128_abs(cst_i128 v) {
  return cst_i128_is_neg(v) ? cst_i128_neg(v) : v;
}

/* ---------- magnitude helpers ---------- */

static int mag_cmp(cst_i128 a, cst_i128 b) {
  if (a.hi != b.hi)
    return a.hi < b.hi ? -1 : 1;
  if (a.lo != b.lo)
    return a.lo < b.lo ? -1 : 1;
  return 0;
}

static cst_i128 mag_add(cst_i128 a, cst_i128 b, int *carry) {
  cst_i128 r;
  r.lo = a.lo + b.lo;
  const uint64_t c = r.lo < a.lo; /* unsigned add wrapped */
  r.hi = a.hi + b.hi + c;
  if (carry)
    *carry = r.hi < a.hi || (c && r.hi == a.hi);
  return r;
}

static cst_i128 mag_sub(cst_i128 a, cst_i128 b) {
  /* Requires a >= b. */
  cst_i128 r;
  r.lo = a.lo - b.lo;
  const uint64_t borrow = a.lo < b.lo;
  r.hi = a.hi - b.hi - borrow;
  return r;
}

static uint64_t mag_shl1(cst_i128 *a) {
  /* Shift left one bit in place; returns the bit shifted out of the top. */
  const uint64_t out = a->hi >> 63;
  a->hi = (a->hi << 1) | (a->lo >> 63);
  a->lo <<= 1;
  return out;
}

/* ---------- comparison ---------- */

cst_i128 cst_i128_mul_expr(cst_i128 a, cst_i128 b) {
  cst_i128 r;
  if (cst_i128_mul(a, b, &r) != 0) {
    const cst_i128 z = {0, 0};
    return z;
  }
  return r;
}

int cst_i128_cmp(cst_i128 a, cst_i128 b) {
  const int an = cst_i128_is_neg(a), bn = cst_i128_is_neg(b);
  if (an != bn)
    return an ? -1 : 1;
  /* Same sign: two's complement compares correctly as unsigned once the signs
   * agree, because the sign bit is the same on both sides. */
  return mag_cmp(a, b);
}

int cst_i128_eq(cst_i128 a, cst_i128 b) {
  return a.lo == b.lo && a.hi == b.hi;
}

/* ---------- addition and subtraction ---------- */

int cst_i128_add(cst_i128 a, cst_i128 b, cst_i128 *out) {
  cst_i128 r;
  r.lo = a.lo + b.lo;
  const uint64_t c = r.lo < a.lo;
  r.hi = a.hi + b.hi + c;

  /* Overflow iff both operands had the same sign and the result's sign
   * differs. */
  const int sa = cst_i128_is_neg(a), sb = cst_i128_is_neg(b);
  const int sr = cst_i128_is_neg(r);
  if (sa == sb && sr != sa)
    return -1;
  *out = r;
  return 0;
}

int cst_i128_sub(cst_i128 a, cst_i128 b, cst_i128 *out) {
  /* a - b == a + (-b). Negating b can itself overflow, and only when b is the
   * smallest representable value; let add do the rest. */
  cst_i128 r;
  r.lo = a.lo - b.lo;
  const uint64_t borrow = a.lo < b.lo;
  r.hi = a.hi - b.hi - borrow;

  /* Overflow iff the operands had different signs and the result's sign is
   * not a's. */
  const int sa = cst_i128_is_neg(a), sb = cst_i128_is_neg(b);
  const int sr = cst_i128_is_neg(r);
  if (sa != sb && sr != sa)
    return -1;
  *out = r;
  return 0;
}

/* ---------- multiplication ---------- */

/* 64x64 -> 128 unsigned multiply, using 32-bit pieces so the result never
 * depends on a 128-bit type existing. */
static void mul_64x64(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi) {
  const uint64_t a0 = a & 0xFFFFFFFFu, a1 = a >> 32;
  const uint64_t b0 = b & 0xFFFFFFFFu, b1 = b >> 32;

  const uint64_t p00 = a0 * b0;
  const uint64_t p01 = a0 * b1;
  const uint64_t p10 = a1 * b0;
  const uint64_t p11 = a1 * b1;

  /* Middle column: the two cross products plus the carry out of p00's upper
   * half. This is where a naive implementation loses bits. */
  const uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFu) + (p10 & 0xFFFFFFFFu);

  *lo = (mid << 32) | (p00 & 0xFFFFFFFFu);
  *hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

int cst_i128_mul(cst_i128 a, cst_i128 b, cst_i128 *out) {
  const int neg = cst_i128_is_neg(a) != cst_i128_is_neg(b);
  const cst_i128 ua = cst_i128_abs(a), ub = cst_i128_abs(b);

  const uint64_t a0 = ua.lo, a1 = ua.hi;
  const uint64_t b0 = ub.lo, b1 = ub.hi;

  /* (a1*2^64 + a0)(b1*2^64 + b0)
   *   = a1*b1*2^128 + (a1*b0 + a0*b1)*2^64 + a0*b0
   *
   * The a1*b1 term starts at bit 128 and so cannot appear in a 128-bit result
   * at all: if it is non-zero the product does not fit, full stop. */
  if (a1 && b1)
    return -1;

  uint64_t lo_lo, lo_hi;
  mul_64x64(a0, b0, &lo_lo, &lo_hi);

  /* The cross terms need their full 128-bit product, not just the low word:
   * anything above bit 63 of a1*b0 + a0*b1 lands past bit 127 of the result
   * and is an overflow. Computing only the low halves was the bug this test
   * caught -- it silently wrapped for operands whose product needed 129+ bits.
   *
   * With a1 and b1 not both set, at most one cross term is non-zero, so their
   * 128-bit sum cannot itself wrap. */
  uint64_t cl, ch, dl, dh;
  mul_64x64(a1, b0, &cl, &ch);
  mul_64x64(a0, b1, &dl, &dh);

  const uint64_t cross_lo = cl + dl;
  const uint64_t cross_carry = cross_lo < cl;
  const uint64_t cross_hi = ch + dh + cross_carry;
  if (cross_hi != 0)
    return -1; /* the cross terms already exceed 128 bits */

  const uint64_t hi_sum = lo_hi + cross_lo;
  if (hi_sum < lo_hi)
    return -1; /* carried past bit 127 */

  cst_i128 r;
  r.lo = lo_lo;
  r.hi = hi_sum;

  /* The result is a signed 128-bit value, so its magnitude must stay within
   * 2^127-1 -- except for the one magnitude that only exists as a negative
   * number: -2^127 is INT128_MIN, so 1 * INT128_MIN must succeed and return
   * INT128_MIN rather than be reported as overflow. Checking only for bits
   * above 127 let 2^127 through and silently produced INT128_MIN for a
   * product the caller had to be told did not fit; rejecting every 2^127
   * magnitude then made the native and software paths disagree the other way.
   * The equivalence test caught both. */
  if (r.hi >> 63) {
    const int neg_min = neg && r.hi == ((uint64_t)1 << 63) && r.lo == 0;
    if (!neg_min)
      return -1;
    *out = r; /* already the INT128_MIN bit pattern */
    return 0;
  }

  if (neg)
    r = cst_i128_neg(r);
  *out = r;
  return 0;
}

/* ---------- division ---------- */

/* Magnitude division: q = a / b, r = a % b, for b != 0. Binary long division,
 * 128 iterations. Simple and obviously correct, which is what this needs to
 * be; the kernel does not divide in tight loops. */
static void mag_divmod(cst_i128 a, cst_i128 b, cst_i128 *q, cst_i128 *r) {
  cst_i128 quot = {0, 0}, rem = {0, 0};

  for (int i = 127; i >= 0; i--) {
    /* rem = (rem << 1) | bit i of a */
    mag_shl1(&rem);
    const uint64_t bit = i >= 64 ? (a.hi >> (i - 64)) & 1 : (a.lo >> i) & 1;
    rem.lo |= bit;

    if (mag_cmp(rem, b) >= 0) {
      rem = mag_sub(rem, b);
      if (i >= 64)
        quot.hi |= (uint64_t)1 << (i - 64);
      else
        quot.lo |= (uint64_t)1 << i;
    }
  }

  *q = quot;
  *r = rem;
}

int cst_i128_divmod(cst_i128 a, cst_i128 b, cst_i128 *q, cst_i128 *r) {
  if (cst_i128_is_zero(b))
    return -1;

  const int neg_q = cst_i128_is_neg(a) != cst_i128_is_neg(b);
  const int neg_r = cst_i128_is_neg(a);

  const cst_i128 ua = cst_i128_abs(a), ub = cst_i128_abs(b);

  /* The one signed overflow: the smallest 128-bit value divided by -1, whose
   * magnitude (2^127) is not representable. */
  if (a.hi == ((uint64_t)1 << 63) && a.lo == 0 && cst_i128_is_neg(b) &&
      ub.lo == 1 && ub.hi == 0)
    return -1;

  cst_i128 mq, mr;
  mag_divmod(ua, ub, &mq, &mr);

  *q = neg_q ? cst_i128_neg(mq) : mq;
  *r = neg_r ? cst_i128_neg(mr) : mr;
  return 0;
}

#endif /* !CST_I128_NATIVE */
