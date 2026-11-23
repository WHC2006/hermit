/* RSA-2048, X.509 and the APK Signature Scheme v2 block.
 *
 * Android 7+ (API 24) verifies installed APKs with the v2 scheme, so a forged
 * app needs: a key, a self-signed certificate over that key, and a v2 block
 * appended to the archive. There is no OpenSSL on the device and none in this
 * tree, so the arithmetic is here: 32-bit limbs in Montgomery form, which has
 * no division in the hot loop.
 *
 * Everything is a function of a seed, because the store names an app by the
 * hash of the APK it produced: the same spec must forge the same bytes twice.
 *
 * The private operation is a plain modexp with d rather than CRT: two 1024-bit
 * exponentiations would be ~4x faster, but a single 2048-bit one costs a few
 * milliseconds and cannot be subtly wrong, which matters more here.
 */

#include "cst_forge.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* ── fixed-size big integers ────────────────────────────────────────── */

/* One word more than 2048 bits: an intermediate product or a doubling of a
 * value below n can need the extra limb, and dropping that carry silently
 * produces wrong arithmetic (which is how this was found). */
#define BN_MAX 65 /* 2048 bits + carry headroom */

typedef struct {
  uint32_t w[BN_MAX];
  int n; /* limbs in use; 0 means zero */
} bn_t;

static void bn_zero(bn_t *a) {
  memset(a->w, 0, sizeof(a->w));
  a->n = 0;
}

static void bn_trim(bn_t *a) {
  while (a->n > 0 && a->w[a->n - 1] == 0) a->n--;
}

static void bn_from_be(bn_t *a, const unsigned char *be, size_t n) {
  bn_zero(a);
  size_t limbs = (n + 3) / 4;
  if (limbs > (size_t)BN_MAX) limbs = BN_MAX;
  for (size_t i = 0; i < limbs; i++) {
    uint32_t v = 0;
    /* Byte k of the limb is the (i*4 + k)-th from the least significant end.
     * Skipping the padding bytes matters: shifting them in would multiply
     * every value by 256 (e = 65537 read back as 0x01000100). */
    for (size_t k = 0; k < 4; k++) {
      size_t pos = i * 4 + k;
      if (pos >= n) break;
      v |= (uint32_t)be[n - 1 - pos] << (8 * k);
    }
    a->w[i] = v;
  }
  a->n = (int)limbs;
  bn_trim(a);
}

static void bn_to_be(const bn_t *a, unsigned char *be, size_t n) {
  memset(be, 0, n);
  for (size_t i = 0; i < n; i++) {
    size_t limb = i / 4, sub = i % 4;
    uint32_t v = limb < (size_t)a->n ? a->w[limb] : 0;
    be[n - 1 - i] = (unsigned char)((v >> (8 * sub)) & 0xff);
  }
}

static void bn_from_u32(bn_t *a, uint32_t v) {
  bn_zero(a);
  if (v) {
    a->w[0] = v;
    a->n = 1;
  }
}

static int bn_cmp(const bn_t *a, const bn_t *b) {
  if (a->n != b->n) return a->n < b->n ? -1 : 1;
  for (int i = a->n - 1; i >= 0; i--)
    if (a->w[i] != b->w[i]) return a->w[i] < b->w[i] ? -1 : 1;
  return 0;
}

static int bn_bits(const bn_t *a) {
  if (a->n == 0) return 0;
  uint32_t top = a->w[a->n - 1];
  int b = 0;
  while (top) {
    b++;
    top >>= 1;
  }
  return (a->n - 1) * 32 + b;
}

static int bn_bit(const bn_t *a, int i) {
  int limb = i / 32;
  if (limb >= a->n) return 0;
  return (a->w[limb] >> (i % 32)) & 1;
}

static void bn_add(bn_t *a, const bn_t *b) {
  int n = a->n > b->n ? a->n : b->n;
  uint64_t carry = 0;
  for (int i = 0; i < n; i++) {
    uint64_t s = (uint64_t)a->w[i] + (i < b->n ? b->w[i] : 0) + carry;
    a->w[i] = (uint32_t)s;
    carry = s >> 32;
  }
  a->n = n;
  if (carry && n < BN_MAX) a->w[a->n++] = (uint32_t)carry;
  bn_trim(a);
}

/** a -= b, assuming a >= b. */
static void bn_sub(bn_t *a, const bn_t *b) {
  int64_t borrow = 0;
  for (int i = 0; i < a->n; i++) {
    int64_t s = (int64_t)a->w[i] - (i < b->n ? (int64_t)b->w[i] : 0) - borrow;
    if (s < 0) {
      s += (int64_t)1 << 32;
      borrow = 1;
    } else {
      borrow = 0;
    }
    a->w[i] = (uint32_t)s;
  }
  bn_trim(a);
}

/** a >>= 1 */
static void bn_shr1(bn_t *a) {
  uint32_t carry = 0;
  for (int i = a->n - 1; i >= 0; i--) {
    uint32_t nv = (a->w[i] >> 1) | (carry << 31);
    carry = a->w[i] & 1;
    a->w[i] = nv;
  }
  bn_trim(a);
}

/** out = a*b (schoolbook; the operands here are at most 32 limbs each). */
static void bn_mul(bn_t *out, const bn_t *a, const bn_t *b) {
  uint32_t t[BN_MAX];
  memset(t, 0, sizeof(t));
  for (int i = 0; i < a->n; i++) {
    uint64_t carry = 0;
    for (int j = 0; j < b->n && i + j < BN_MAX; j++) {
      uint64_t v = (uint64_t)t[i + j] + (uint64_t)a->w[i] * b->w[j] + carry;
      t[i + j] = (uint32_t)v;
      carry = v >> 32;
    }
    int idx = i + b->n;
    while (carry && idx < BN_MAX) {
      uint64_t v = (uint64_t)t[idx] + carry;
      t[idx] = (uint32_t)v;
      carry = v >> 32;
      idx++;
    }
  }
  bn_zero(out);
  memcpy(out->w, t, sizeof(t));
  out->n = BN_MAX;
  bn_trim(out);
}

/* ── Montgomery multiplication ──────────────────────────────────────── */

typedef struct {
  bn_t n;
  int s;
  uint32_t n0inv; /* -n^-1 mod 2^32 */
  bn_t rr;        /* R^2 mod n */
} mont_t;

/** out = a*b*R^-1 mod n (CIOS). out must not alias a or b. */
static void mont_mul(const mont_t *m, const bn_t *a, const bn_t *b, bn_t *out) {
  uint32_t t[BN_MAX + 2];
  int s = m->s;
  memset(t, 0, sizeof(t));
  for (int i = 0; i < s; i++) {
    uint64_t carry = 0;
    uint32_t ai = i < a->n ? a->w[i] : 0;
    for (int j = 0; j < s; j++) {
      uint64_t v = (uint64_t)t[j] + (uint64_t)ai * (j < b->n ? b->w[j] : 0) + carry;
      t[j] = (uint32_t)v;
      carry = v >> 32;
    }
    uint64_t v = (uint64_t)t[s] + carry;
    t[s] = (uint32_t)v;
    t[s + 1] = (uint32_t)(v >> 32);

    uint32_t q = t[0] * m->n0inv;
    carry = 0;
    for (int j = 0; j < s; j++) {
      uint64_t w = (uint64_t)t[j] + (uint64_t)q * m->n.w[j] + carry;
      t[j] = (uint32_t)w;
      carry = w >> 32;
    }
    v = (uint64_t)t[s] + carry;
    t[s] = (uint32_t)v;
    t[s + 1] += (uint32_t)(v >> 32);
    for (int j = 0; j < s + 1; j++) t[j] = t[j + 1];
    t[s + 1] = 0;
  }
  bn_zero(out);
  int n = 0;
  for (int i = 0; i < s + 1; i++) {
    out->w[i] = t[i];
    if (t[i]) n = i + 1;
  }
  out->n = n;
  if (bn_cmp(out, &m->n) >= 0) bn_sub(out, &m->n);
  bn_trim(out);
}

/** R mod n and R^2 mod n by repeated doubling (R = 2^(32s)). */
static void mont_setup(mont_t *m, const bn_t *n) {
  memset(m, 0, sizeof(*m));
  m->n = *n;
  m->s = n->n;
  uint32_t inv = n->w[0];
  uint32_t x = inv;
  for (int i = 0; i < 5; i++) x *= 2 - inv * x;
  m->n0inv = (uint32_t)(0u - x);

  bn_t r;
  bn_zero(&r);
  r.w[0] = 1;
  r.n = 1;
  for (int i = 0; i < 32 * m->s; i++) {
    bn_add(&r, &r);
    if (bn_cmp(&r, &m->n) >= 0) bn_sub(&r, &m->n);
  }
  m->rr = r;
  for (int i = 0; i < 32 * m->s; i++) {
    bn_add(&m->rr, &m->rr);
    if (bn_cmp(&m->rr, &m->n) >= 0) bn_sub(&m->rr, &m->n);
  }
}

/** out = base^exp mod n. */
static void bn_modexp(const mont_t *m, const bn_t *base, const bn_t *exp,
                      bn_t *out) {
  bn_t one, bm, acc, tmp;
  bn_from_u32(&one, 1);

  bn_t red = *base;
  while (bn_cmp(&red, &m->n) >= 0) bn_sub(&red, &m->n);
  mont_mul(m, &red, &m->rr, &bm);  /* base * R mod n */
  mont_mul(m, &one, &m->rr, &acc); /* 1 * R mod n */
  int bits = bn_bits(exp);
  for (int i = bits - 1; i >= 0; i--) {
    mont_mul(m, &acc, &acc, &tmp);
    acc = tmp;
    if (bn_bit(exp, i)) {
      mont_mul(m, &acc, &bm, &tmp);
      acc = tmp;
    }
  }
  mont_mul(m, &acc, &one, out); /* out of Montgomery form */
  bn_trim(out);
}

/** out = a^-1 mod n (n odd), binary extended GCD. */
static int bn_modinv(bn_t *out, const bn_t *a, const bn_t *n) {
  if (a->n == 0) return -1;
  bn_t u = *a, v = *n, x1, x2;
  bn_from_u32(&x1, 1);
  bn_zero(&x2);
  while (!(u.n == 1 && u.w[0] == 1)) {
    if (u.n == 0 || v.n == 0) return -1;
    while ((u.w[0] & 1) == 0) {
      bn_shr1(&u);
      if (x1.w[0] & 1) bn_add(&x1, n);
      bn_shr1(&x1);
    }
    while ((v.w[0] & 1) == 0) {
      bn_shr1(&v);
      if (x2.w[0] & 1) bn_add(&x2, n);
      bn_shr1(&x2);
    }
    if (bn_cmp(&u, &v) >= 0) {
      bn_sub(&u, &v);
      if (bn_cmp(&x1, &x2) >= 0) bn_sub(&x1, &x2);
      else {
        bn_add(&x1, n);
        bn_sub(&x1, &x2);
      }
    } else {
      bn_sub(&v, &u);
      if (bn_cmp(&x2, &x1) >= 0) bn_sub(&x2, &x1);
      else {
        bn_add(&x2, n);
        bn_sub(&x2, &x1);
      }
    }
  }
  *out = x1;
  return 0;
}

static uint32_t bn_mod_small(const bn_t *a, uint32_t m);

/** out = a / d for a small divisor d; returns the remainder. */
static uint32_t bn_div_small(bn_t *out, const bn_t *a, uint32_t d) {
  bn_zero(out);
  uint64_t rem = 0;
  for (int i = a->n - 1; i >= 0; i--) {
    uint64_t cur = (rem << 32) | a->w[i];
    out->w[i] = (uint32_t)(cur / d);
    rem = cur % d;
  }
  out->n = a->n;
  bn_trim(out);
  return (uint32_t)rem;
}

/** out = 65537^-1 mod m, with m possibly even.
 *
 *  The binary extended GCD above needs an odd modulus, but both phi and p-1
 *  are even, so the inverse is found from the definition instead: with e
 *  prime and gcd(e, m) = 1 there is exactly one k in [1, e) with
 *
 *      e*d = 1 + k*m,
 *
 *  which also makes d < m as RSA requires. Scanning k costs e-1 additions of
 *  a 2048-bit number — a few milliseconds, once per key. */
static int bn_inv_e(bn_t *out, const bn_t *m) {
  const uint32_t e = 65537;
  bn_t num;
  bn_from_u32(&num, 1); /* k = 0: 1 + 0*m */
  for (uint32_t k = 1; k < e; k++) {
    bn_add(&num, m);
    if (bn_mod_small(&num, e) == 0) {
      bn_div_small(out, &num, e);
      return 0;
    }
  }
  return -1;
}

/* ── deterministic RNG (SHA-256 counter mode) ───────────────────────── */

typedef struct {
  unsigned char key[32];
  uint64_t counter;
  unsigned char pool[32];
  size_t used;
} drbg_t;

static void drbg_init(drbg_t *d, const void *seed, size_t n) {
  memset(d, 0, sizeof(*d));
  if (seed && n) {
    cst_forge_sha256_ctx c;
    cst_forge_sha256_init(&c);
    static const char tag[] = "cst-forge-key-v1";
    cst_forge_sha256_update(&c, tag, sizeof(tag));
    cst_forge_sha256_update(&c, seed, n);
    cst_forge_sha256_final(&c, d->key);
  } else {
    unsigned char mix[48];
    uint64_t t = 0x9e3779b97f4a7c15ull;
    uint64_t addr = (uint64_t)(uintptr_t)&t;
    for (int i = 0; i < 6; i++) {
      t = t * 6364136223846793005ull + 1442695040888963407ull;
      memcpy(mix + i * 8, &t, 8);
    }
    memcpy(mix + 40, &addr, 8);
    cst_forge_sha256(mix, sizeof(mix), d->key);
  }
  d->counter = 0;
  d->used = 32;
}

static void drbg_bytes(drbg_t *d, void *out, size_t n) {
  unsigned char *p = out;
  while (n) {
    if (d->used == 32) {
      cst_forge_sha256_ctx c;
      cst_forge_sha256_init(&c);
      cst_forge_sha256_update(&c, d->key, 32);
      unsigned char cb[8];
      for (int i = 0; i < 8; i++) cb[i] = (unsigned char)(d->counter >> (8 * i));
      cst_forge_sha256_update(&c, cb, 8);
      cst_forge_sha256_final(&c, d->pool);
      d->counter++;
      d->used = 0;
    }
    size_t take = 32 - d->used;
    if (take > n) take = n;
    memcpy(p, d->pool + d->used, take);
    d->used += take;
    p += take;
    n -= take;
  }
}

static uint32_t drbg_u32(drbg_t *d) {
  uint32_t v;
  drbg_bytes(d, &v, sizeof(v));
  return v;
}

/* ── primality (Miller-Rabin) ───────────────────────────────────────── */

static const unsigned SMALL_PRIMES[] = {
    3,   5,   7,   11,  13,  17,  19,  23,  29,  31,  37,  41,  43,  47,
    53,  59,  61,  67,  71,  73,  79,  83,  89,  97,  101, 103, 107, 109,
    113, 127, 131, 137, 139, 149, 151, 157, 163, 167, 173, 179, 181, 191,
    193, 197, 199, 211, 223, 227, 229, 233, 239, 241, 251, 257, 263, 269,
    271, 277, 281, 283, 293, 307, 311, 313, 317, 331, 337, 347, 349, 353,
    359, 367, 373, 379, 383, 389, 397, 401, 409, 419, 421, 431, 433, 439,
    443, 449, 457, 461, 463, 467, 479, 487, 491, 499, 503, 509};

static uint32_t bn_mod_small(const bn_t *a, uint32_t m) {
  uint64_t rem = 0;
  for (int i = a->n - 1; i >= 0; i--) rem = ((rem << 32) | a->w[i]) % m;
  return (uint32_t)rem;
}

static int is_probable_prime(const bn_t *n, drbg_t *rng, int rounds) {
  if (n->n == 0) return 0;
  if ((n->w[0] & 1) == 0) return 0;
  if (n->n == 1 && n->w[0] < 4) return 1;

  bn_t one;
  bn_from_u32(&one, 1);

  bn_t nm1 = *n;
  bn_sub(&nm1, &one);
  bn_t d = nm1;
  int k = 0;
  while ((d.w[0] & 1) == 0) {
    bn_shr1(&d);
    k++;
  }

  mont_t m;
  mont_setup(&m, n);

  bn_t lo;
  bn_from_u32(&lo, 2);

  for (int r = 0; r < rounds; r++) {
    bn_t a;
    int limbs = n->n;
    for (;;) {
      memset(a.w, 0, sizeof(a.w));
      for (int i = 0; i < limbs; i++) a.w[i] = drbg_u32(rng);
      a.n = limbs;
      a.w[limbs - 1] &= 0x7fffffffu;
      bn_trim(&a);
      if (a.n >= 1 && bn_cmp(&a, &lo) >= 0 && bn_cmp(&a, &nm1) < 0) break;
    }
    bn_t x;
    bn_modexp(&m, &a, &d, &x);
    if (x.n == 1 && x.w[0] == 1) continue;
    if (bn_cmp(&x, &nm1) == 0) continue;
    int witness = 1;
    for (int i = 1; i < k; i++) {
      bn_t two, sq;
      bn_from_u32(&two, 2);
      bn_modexp(&m, &x, &two, &sq);
      x = sq;
      if (bn_cmp(&x, &nm1) == 0) {
        witness = 0;
        break;
      }
      if (x.n == 1 && x.w[0] == 1) break;
    }
    if (witness) return 0;
  }
  return 1;
}

/** A random odd prime with exactly `bits` bits (top two bits set, so the
 *  product of two of them is exactly twice that many bits). */
static int random_prime(bn_t *out, int bits, drbg_t *rng) {
  int limbs = (bits + 31) / 32;
  for (int attempt = 0; attempt < 50000; attempt++) {
    bn_t c;
    memset(c.w, 0, sizeof(c.w));
    for (int i = 0; i < limbs; i++) c.w[i] = drbg_u32(rng);
    c.n = limbs;
    int top = bits - (limbs - 1) * 32;
    if (top < 32) c.w[limbs - 1] &= (1u << top) - 1;
    c.w[limbs - 1] |= 1u << (top - 1);
    if (top >= 2) c.w[limbs - 1] |= 1u << (top - 2);
    c.w[0] |= 1;
    bn_trim(&c);

    int composite = 0;
    for (size_t i = 0; i < sizeof(SMALL_PRIMES) / sizeof(SMALL_PRIMES[0]); i++)
      if (bn_mod_small(&c, SMALL_PRIMES[i]) == 0) {
        composite = 1;
        break;
      }
    if (composite) continue;
    if (!is_probable_prime(&c, rng, 24)) continue;
    *out = c;
    return 0;
  }
  return -1;
}

/* ── the key ────────────────────────────────────────────────────────── */

static const unsigned char RSA_E[3] = {0x01, 0x00, 0x01}; /* 65537 */

int cst_forge_rsa_generate(cst_rsa_key_t *k, const void *seed, size_t seed_n,
                           char *err, size_t err_sz) {
  char dummy[128];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!k) {
    snprintf(err, err_sz, "no key");
    return -1;
  }
  memset(k, 0, sizeof(*k));
  err[0] = 0;

  drbg_t rng;
  drbg_init(&rng, seed, seed_n);

  bn_t e, p, q, n, phi, d, dp, dq, qinv;
  bn_from_be(&e, RSA_E, sizeof(RSA_E));
  bn_t one;
  bn_from_u32(&one, 1);

  for (int attempt = 0; attempt < 64; attempt++) {
    if (random_prime(&p, 1024, &rng) != 0 ||
        random_prime(&q, 1024, &rng) != 0) {
      snprintf(err, err_sz, "no prime found");
      return -1;
    }
    /* Keep q < p so qinv has no modulus reduction to do. */
    if (bn_cmp(&q, &p) > 0) {
      bn_t t = p;
      p = q;
      q = t;
    }
    if (bn_cmp(&p, &q) == 0) continue;

    bn_mul(&n, &p, &q);
    if (bn_bits(&n) != 2048) continue;

    bn_t p1 = p, q1 = q;
    bn_sub(&p1, &one);
    bn_sub(&q1, &one);
    bn_mul(&phi, &p1, &q1);

    /* dp = e^-1 mod (p-1), dq = e^-1 mod (q-1), d = e^-1 mod phi. */
    if (bn_inv_e(&d, &phi) != 0) continue;
    if (bn_inv_e(&dp, &p1) != 0) continue;
    if (bn_inv_e(&dq, &q1) != 0) continue;
    /* q < p, so this is a plain inverse mod an odd prime. */
    if (bn_modinv(&qinv, &q, &p) != 0) continue;

    bn_to_be(&n, k->n, CST_FORGE_RSA_BYTES);
    bn_to_be(&e, k->e, CST_FORGE_RSA_BYTES);
    bn_to_be(&d, k->d, CST_FORGE_RSA_BYTES);
    bn_to_be(&p, k->p, CST_FORGE_RSA_BYTES / 2);
    bn_to_be(&q, k->q, CST_FORGE_RSA_BYTES / 2);
    bn_to_be(&dp, k->dp, CST_FORGE_RSA_BYTES / 2);
    bn_to_be(&dq, k->dq, CST_FORGE_RSA_BYTES / 2);
    bn_to_be(&qinv, k->qinv, CST_FORGE_RSA_BYTES / 2);
    if (err_sz) err[0] = 0;
    return 0;
  }
  snprintf(err, err_sz, "no usable key after 64 attempts");
  return -1;
}

/** Raw exponentiation on a 256-byte big-endian input. */
static int rsa_exp(const cst_rsa_key_t *k, const unsigned char *in,
                   const unsigned char *exp_be, unsigned char *out) {
  bn_t n, x, e;
  bn_from_be(&n, k->n, CST_FORGE_RSA_BYTES);
  bn_from_be(&x, in, CST_FORGE_RSA_BYTES);
  bn_from_be(&e, exp_be, CST_FORGE_RSA_BYTES);
  if (bn_cmp(&x, &n) >= 0) return -1;
  mont_t m;
  mont_setup(&m, &n);
  bn_t r;
  bn_modexp(&m, &x, &e, &r);
  bn_to_be(&r, out, CST_FORGE_RSA_BYTES);
  return 0;
}

int cst_forge_rsa_public(const cst_rsa_key_t *k, const unsigned char *in,
                         unsigned char out[CST_FORGE_RSA_BYTES]) {
  if (!k || !in || !out) return -1;
  return rsa_exp(k, in, k->e, out);
}

int cst_forge_rsa_private(const cst_rsa_key_t *k, const unsigned char *in,
                          unsigned char out[CST_FORGE_RSA_BYTES]) {
  if (!k || !in || !out) return -1;
  return rsa_exp(k, in, k->d, out);
}

/* DigestInfo prefix for SHA-256 (RFC 8017 §9.2, note 1). */
static const unsigned char SHA256_DIGESTINFO[19] = {
    0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
    0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};

int cst_forge_rsa_sign_sha256(const cst_rsa_key_t *k, const void *msg, size_t n,
                              unsigned char out[CST_FORGE_RSA_BYTES]) {
  if (!k || !out || (n && !msg)) return -1;
  unsigned char digest[32];
  cst_forge_sha256(msg, n, digest);

  unsigned char em[CST_FORGE_RSA_BYTES];
  const size_t tlen = sizeof(SHA256_DIGESTINFO) + sizeof(digest);
  const size_t ps = CST_FORGE_RSA_BYTES - tlen - 3;
  em[0] = 0x00;
  em[1] = 0x01;
  memset(em + 2, 0xff, ps);
  em[2 + ps] = 0x00;
  memcpy(em + 3 + ps, SHA256_DIGESTINFO, sizeof(SHA256_DIGESTINFO));
  memcpy(em + 3 + ps + sizeof(SHA256_DIGESTINFO), digest, sizeof(digest));

  return cst_forge_rsa_private(k, em, out);
}

/* ── DER ────────────────────────────────────────────────────────────── */

static int der_len(unsigned char *p, size_t n) {
  if (n < 0x80) {
    p[0] = (unsigned char)n;
    return 1;
  }
  if (n <= 0xff) {
    p[0] = 0x81;
    p[1] = (unsigned char)n;
    return 2;
  }
  p[0] = 0x82;
  p[1] = (unsigned char)(n >> 8);
  p[2] = (unsigned char)n;
  return 3;
}

/** Append tag + length + content. */
static int der_tlv(cst_fbuf_t *out, unsigned tag, const void *content,
                   size_t n) {
  unsigned char hdr[4];
  int hl = der_len(hdr + 1, n);
  hdr[0] = (unsigned char)tag;
  if (cst_fbuf_put(out, hdr, (size_t)hl + 1) != 0) return -1;
  return cst_fbuf_put(out, content, n);
}

/** Wrap an already-built content buffer in a tag. */
static int der_wrap(cst_fbuf_t *out, unsigned tag, const cst_fbuf_t *content) {
  return der_tlv(out, tag, content->p, content->len);
}

static int der_int_be(cst_fbuf_t *out, const unsigned char *be, size_t n) {
  while (n > 1 && be[0] == 0) {
    be++;
    n--;
  }
  unsigned char tmp[CST_FORGE_RSA_BYTES + 1];
  size_t off = 0;
  if (n == 0) {
    tmp[0] = 0;
    off = 0;
    n = 1;
  } else if (be[0] & 0x80) {
    tmp[0] = 0;
    off = 1;
  }
  if (off) memcpy(tmp + 1, be, n);
  return der_tlv(out, 0x02, off ? tmp : be, n + off);
}

static int der_null(cst_fbuf_t *out) { return der_tlv(out, 0x05, "", 0); }

static int der_oid(cst_fbuf_t *out, const unsigned char *oid, size_t n) {
  return der_tlv(out, 0x06, oid, n);
}

static int der_utf8(cst_fbuf_t *out, const char *s) {
  return der_tlv(out, 0x0c, s, strlen(s));
}

/* 1.2.840.113549.1.1.1 (rsaEncryption) */
static const unsigned char OID_RSA[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d,
                                        0x01, 0x01, 0x01};
/* 1.2.840.113549.1.1.11 (sha256WithRSAEncryption) */
static const unsigned char OID_SHA256_RSA[] = {0x2a, 0x86, 0x48, 0x86, 0xf7,
                                               0x0d, 0x01, 0x01, 0x0b};
/* 2.5.4.3 (CN) */
static const unsigned char OID_CN[] = {0x55, 0x04, 0x03};
/* 2.5.4.10 (O) */
static const unsigned char OID_O[] = {0x55, 0x04, 0x0a};

/** AlgorithmIdentifier for sha256WithRSAEncryption. */
static int der_sig_alg(cst_fbuf_t *out) {
  cst_fbuf_t body;
  cst_fbuf_init(&body);
  int rc = der_oid(&body, OID_SHA256_RSA, sizeof(OID_SHA256_RSA));
  if (rc == 0) rc = der_null(&body);
  if (rc == 0) rc = der_wrap(out, 0x30, &body);
  cst_fbuf_free(&body);
  return rc;
}

int cst_forge_rsa_spki(const cst_rsa_key_t *k, cst_fbuf_t *out) {
  if (!k || !out) return -1;
  /* RSAPublicKey ::= SEQUENCE { modulus INTEGER, publicExponent INTEGER } */
  cst_fbuf_t rsapub;
  cst_fbuf_init(&rsapub);
  int rc = der_int_be(&rsapub, k->n, CST_FORGE_RSA_BYTES);
  if (rc == 0) rc = der_int_be(&rsapub, k->e, CST_FORGE_RSA_BYTES);
  cst_fbuf_t rsapub_tlv;
  cst_fbuf_init(&rsapub_tlv);
  if (rc == 0) rc = der_wrap(&rsapub_tlv, 0x30, &rsapub);

  /* AlgorithmIdentifier ::= SEQUENCE { rsaEncryption, NULL } */
  cst_fbuf_t alg;
  cst_fbuf_init(&alg);
  if (rc == 0) rc = der_oid(&alg, OID_RSA, sizeof(OID_RSA));
  if (rc == 0) rc = der_null(&alg);
  cst_fbuf_t alg_tlv;
  cst_fbuf_init(&alg_tlv);
  if (rc == 0) rc = der_wrap(&alg_tlv, 0x30, &alg);

  /* BIT STRING with zero unused bits, wrapping the RSAPublicKey TLV. */
  cst_fbuf_t bits;
  cst_fbuf_init(&bits);
  if (rc == 0) rc = cst_fbuf_u8(&bits, 0);
  if (rc == 0 && cst_fbuf_put(&bits, rsapub_tlv.p, rsapub_tlv.len) != 0) rc = -1;
  cst_fbuf_t bits_tlv;
  cst_fbuf_init(&bits_tlv);
  if (rc == 0) rc = der_wrap(&bits_tlv, 0x03, &bits);

  if (rc == 0) {
    cst_fbuf_t spi;
    cst_fbuf_init(&spi);
    if (cst_fbuf_put(&spi, alg_tlv.p, alg_tlv.len) != 0 ||
        cst_fbuf_put(&spi, bits_tlv.p, bits_tlv.len) != 0)
      rc = -1;
    if (rc == 0) rc = der_wrap(out, 0x30, &spi);
    cst_fbuf_free(&spi);
  }

  cst_fbuf_free(&rsapub);
  cst_fbuf_free(&rsapub_tlv);
  cst_fbuf_free(&alg);
  cst_fbuf_free(&alg_tlv);
  cst_fbuf_free(&bits);
  cst_fbuf_free(&bits_tlv);
  return rc;
}

/** One RelativeDistinguishedName: SET { SEQUENCE { OID, UTF8String } }. */
static int der_rdn(cst_fbuf_t *out, const unsigned char *oid, size_t oid_n,
                   const char *value) {
  cst_fbuf_t atv;
  cst_fbuf_init(&atv);
  int rc = der_oid(&atv, oid, oid_n);
  if (rc == 0) rc = der_utf8(&atv, value);
  cst_fbuf_t atv_tlv;
  cst_fbuf_init(&atv_tlv);
  if (rc == 0) rc = der_wrap(&atv_tlv, 0x30, &atv);
  if (rc == 0) rc = der_wrap(out, 0x31, &atv_tlv);
  cst_fbuf_free(&atv);
  cst_fbuf_free(&atv_tlv);
  return rc;
}

int cst_forge_rsa_cert(const cst_rsa_key_t *k, cst_fbuf_t *out) {
  if (!k || !out) return -1;
  int rc = 0;

  cst_fbuf_t spki;
  cst_fbuf_init(&spki);
  rc = cst_forge_rsa_spki(k, &spki);

  /* Serial: a stable function of the modulus, positive and non-zero. */
  unsigned char h[32];
  cst_forge_sha256(k->n, CST_FORGE_RSA_BYTES, h);
  unsigned char serial[8];
  memcpy(serial, h, 8);
  serial[0] &= 0x7f;
  if (!(serial[0] | serial[1] | serial[2] | serial[3] | serial[4] |
        serial[5] | serial[6] | serial[7]))
    serial[7] = 1;

  /* Name: CN=cst-forge, O=hermit */
  cst_fbuf_t name;
  cst_fbuf_init(&name);
  if (rc == 0) rc = der_rdn(&name, OID_CN, sizeof(OID_CN), "cst-forge");
  if (rc == 0) rc = der_rdn(&name, OID_O, sizeof(OID_O), "hermit");
  cst_fbuf_t name_tlv;
  cst_fbuf_init(&name_tlv);
  if (rc == 0) rc = der_wrap(&name_tlv, 0x30, &name);

  /* Validity: fixed dates keep the certificate reproducible. */
  cst_fbuf_t validity;
  cst_fbuf_init(&validity);
  if (rc == 0) rc = der_tlv(&validity, 0x17, "200101000000Z", 13);
  if (rc == 0) rc = der_tlv(&validity, 0x17, "491231235959Z", 13);
  cst_fbuf_t validity_tlv;
  cst_fbuf_init(&validity_tlv);
  if (rc == 0) rc = der_wrap(&validity_tlv, 0x30, &validity);

  /* TBSCertificate */
  cst_fbuf_t tbs;
  cst_fbuf_init(&tbs);
  if (rc == 0) rc = der_tlv(&tbs, 0xa0, "\x02\x01\x02", 3); /* v3 */
  if (rc == 0) rc = der_int_be(&tbs, serial, sizeof(serial));
  if (rc == 0) rc = der_sig_alg(&tbs);
  if (rc == 0 && cst_fbuf_put(&tbs, name_tlv.p, name_tlv.len) != 0) rc = -1;
  if (rc == 0 && cst_fbuf_put(&tbs, validity_tlv.p, validity_tlv.len) != 0)
    rc = -1;
  if (rc == 0 && cst_fbuf_put(&tbs, name_tlv.p, name_tlv.len) != 0) rc = -1;
  if (rc == 0 && cst_fbuf_put(&tbs, spki.p, spki.len) != 0) rc = -1;
  cst_fbuf_t tbs_tlv;
  cst_fbuf_init(&tbs_tlv);
  if (rc == 0) rc = der_wrap(&tbs_tlv, 0x30, &tbs);

  unsigned char sig[CST_FORGE_RSA_BYTES];
  if (rc == 0) rc = cst_forge_rsa_sign_sha256(k, tbs.p, tbs.len, sig);

  cst_fbuf_t sig_bits;
  cst_fbuf_init(&sig_bits);
  if (rc == 0) rc = cst_fbuf_u8(&sig_bits, 0);
  if (rc == 0 && cst_fbuf_put(&sig_bits, sig, sizeof(sig)) != 0) rc = -1;
  cst_fbuf_t sig_tlv;
  cst_fbuf_init(&sig_tlv);
  if (rc == 0) rc = der_wrap(&sig_tlv, 0x03, &sig_bits);

  cst_fbuf_t cert;
  cst_fbuf_init(&cert);
  if (rc == 0 && cst_fbuf_put(&cert, tbs_tlv.p, tbs_tlv.len) != 0) rc = -1;
  if (rc == 0) rc = der_sig_alg(&cert);
  if (rc == 0 && cst_fbuf_put(&cert, sig_tlv.p, sig_tlv.len) != 0) rc = -1;
  if (rc == 0) rc = der_wrap(out, 0x30, &cert);

  cst_fbuf_free(&spki);
  cst_fbuf_free(&name);
  cst_fbuf_free(&name_tlv);
  cst_fbuf_free(&validity);
  cst_fbuf_free(&validity_tlv);
  cst_fbuf_free(&tbs);
  cst_fbuf_free(&tbs_tlv);
  cst_fbuf_free(&sig_bits);
  cst_fbuf_free(&sig_tlv);
  cst_fbuf_free(&cert);
  return rc;
}

/* ── APK Signature Scheme v2 ────────────────────────────────────────── */

#define APK_SIG_BLOCK_MAGIC "APK Sig Block 42"
#define APK_SIG_BLOCK_MAGIC_LEN 16
#define V2_BLOCK_ID 0x7109871au
#define PADDING_BLOCK_ID 0x42726577u
#define SIG_ALG_RSA_PKCS1_SHA256 0x0103u
#define V2_CHUNK (1024u * 1024u)

/** uint32 length prefix + bytes. */
static int lp_put(cst_fbuf_t *out, const void *p, size_t n) {
  if (cst_fbuf_u32le(out, (uint32_t)n) != 0) return -1;
  return cst_fbuf_put(out, p, n);
}

static int lp_fbuf(cst_fbuf_t *out, const cst_fbuf_t *src) {
  return lp_put(out, src->p, src->len);
}

typedef struct {
  const unsigned char *p;
  size_t n;
} apk_seg_t;

/** The v2 top-level digest over the three protected sections, chunked at
 *  1 MiB as the scheme requires. */
static void apk_v2_digest(const apk_seg_t *seg, int nseg, unsigned char out[32]) {
  uint32_t chunks = 0;
  for (int i = 0; i < nseg; i++)
    chunks += (uint32_t)((seg[i].n + V2_CHUNK - 1) / V2_CHUNK);

  cst_forge_sha256_ctx top;
  cst_forge_sha256_init(&top);
  unsigned char tag = 0x5a;
  unsigned char cbuf[4];
  cbuf[0] = (unsigned char)chunks;
  cbuf[1] = (unsigned char)(chunks >> 8);
  cbuf[2] = (unsigned char)(chunks >> 16);
  cbuf[3] = (unsigned char)(chunks >> 24);
  cst_forge_sha256_update(&top, &tag, 1);
  cst_forge_sha256_update(&top, cbuf, 4);

  for (int i = 0; i < nseg; i++) {
    for (size_t off = 0; off < seg[i].n; off += V2_CHUNK) {
      size_t take = seg[i].n - off;
      if (take > V2_CHUNK) take = V2_CHUNK;
      cst_forge_sha256_ctx c;
      cst_forge_sha256_init(&c);
      unsigned char ctag = 0xa5;
      unsigned char l[4];
      l[0] = (unsigned char)take;
      l[1] = (unsigned char)(take >> 8);
      l[2] = (unsigned char)(take >> 16);
      l[3] = (unsigned char)(take >> 24);
      cst_forge_sha256_update(&c, &ctag, 1);
      cst_forge_sha256_update(&c, l, 4);
      cst_forge_sha256_update(&c, seg[i].p + off, take);
      unsigned char d[32];
      cst_forge_sha256_final(&c, d);
      cst_forge_sha256_update(&top, d, sizeof(d));
    }
  }
  cst_forge_sha256_final(&top, out);
}

int cst_forge_apk_v2_sign(cst_fbuf_t *apk, const cst_zip_new_ent_t *ents, int n,
                          const cst_rsa_key_t *k, char *err, size_t err_sz) {
  char dummy[256];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!apk || !ents || n <= 0 || !k) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  err[0] = 0;

  /* Write the unsigned archive first: the writer is the single source of
   * truth for local headers, CRCs and the central directory. */
  if (cst_forge_zip_write(apk, ents, n, err, err_sz) != 0) return -1;
  if (apk->len < 22) {
    snprintf(err, err_sz, "archive too small");
    return -1;
  }
  cst_zip_t z;
  if (cst_forge_zip_open(&z, apk->p, apk->len) != 0) {
    snprintf(err, err_sz, "archive does not parse back");
    return -1;
  }
  size_t body_n = z.cd_off;
  size_t eocd_off = apk->len - 22;
  size_t cd_n = eocd_off - body_n;
  cst_forge_zip_close(&z);
  if (body_n == 0 || cd_n == 0 || eocd_off <= body_n ||
      memcmp(apk->p + eocd_off, "PK\x05\x06", 4) != 0) {
    snprintf(err, err_sz, "unexpected archive layout");
    return -1;
  }

  /* The EOCD as hashed names the signing block's offset; the copy written
   * after signing names the real central directory. They differ by the block
   * size, so keep a template. */
  unsigned char eocd_hashed[22];
  memcpy(eocd_hashed, apk->p + eocd_off, sizeof(eocd_hashed));
  /* Already body_n, because the unsigned archive put the CD there. */
  if ((uint32_t)(eocd_hashed[16] | (eocd_hashed[17] << 8) |
                 (eocd_hashed[18] << 16) | ((uint32_t)eocd_hashed[19] << 24)) !=
      (uint32_t)body_n) {
    snprintf(err, err_sz, "central directory offset mismatch");
    return -1;
  }

  apk_seg_t seg[3] = {{apk->p, body_n},
                      {apk->p + body_n, cd_n},
                      {eocd_hashed, sizeof(eocd_hashed)}};
  unsigned char digest[32];
  apk_v2_digest(seg, 3, digest);

  cst_fbuf_t spki, cert, value;
  cst_fbuf_init(&spki);
  cst_fbuf_init(&cert);
  cst_fbuf_init(&value);
  int rc = 0;
  if (rc == 0) rc = cst_forge_rsa_spki(k, &spki);
  if (rc == 0) rc = cst_forge_rsa_cert(k, &cert);

  /* digests: a length-prefixed sequence of length-prefixed records, where a
   * record is uint32 algorithm id plus the length-prefixed digest itself. */
  cst_fbuf_t rec, digs, digs_lp;
  cst_fbuf_init(&rec);
  cst_fbuf_init(&digs);
  cst_fbuf_init(&digs_lp);
  if (rc == 0) rc = cst_fbuf_u32le(&rec, SIG_ALG_RSA_PKCS1_SHA256);
  if (rc == 0) rc = lp_put(&rec, digest, sizeof(digest));
  if (rc == 0) rc = lp_fbuf(&digs, &rec);
  if (rc == 0) rc = lp_fbuf(&digs_lp, &digs);

  /* certificates */
  cst_fbuf_t certs, certs_lp;
  cst_fbuf_init(&certs);
  cst_fbuf_init(&certs_lp);
  if (rc == 0) rc = lp_fbuf(&certs, &cert);
  if (rc == 0) rc = lp_fbuf(&certs_lp, &certs);

  /* signed data = digests || certificates || no additional attributes */
  cst_fbuf_t sd, attrs;
  cst_fbuf_init(&sd);
  cst_fbuf_init(&attrs);
  if (rc == 0) rc = cst_fbuf_u32le(&attrs, 0);
  if (rc == 0 && cst_fbuf_put(&sd, digs_lp.p, digs_lp.len) != 0) rc = -1;
  if (rc == 0 && cst_fbuf_put(&sd, certs_lp.p, certs_lp.len) != 0) rc = -1;
  if (rc == 0 && cst_fbuf_put(&sd, attrs.p, attrs.len) != 0) rc = -1;

  unsigned char sig[CST_FORGE_RSA_BYTES];
  if (rc == 0) rc = cst_forge_rsa_sign_sha256(k, sd.p, sd.len, sig);
  if (rc != 0) {
    snprintf(err, err_sz, "signing failed");
    goto done;
  }

  /* signatures (length-prefixed sequence of length-prefixed records) */
  cst_fbuf_t srec, sigs, sigs_lp, signer, signers, signers_lp;
  cst_fbuf_init(&srec);
  cst_fbuf_init(&sigs);
  cst_fbuf_init(&sigs_lp);
  cst_fbuf_init(&signer);
  cst_fbuf_init(&signers);
  cst_fbuf_init(&signers_lp);
  if (cst_fbuf_u32le(&srec, SIG_ALG_RSA_PKCS1_SHA256) != 0 ||
      lp_put(&srec, sig, sizeof(sig)) != 0)
    rc = -1;
  if (rc == 0) rc = lp_fbuf(&sigs, &srec);
  if (rc == 0) rc = lp_fbuf(&sigs_lp, &sigs);
  /* signer := lp(signed data) || lp(signatures) || lp(public key) */
  if (rc == 0) rc = lp_fbuf(&signer, &sd);
  if (rc == 0 && cst_fbuf_put(&signer, sigs_lp.p, sigs_lp.len) != 0) rc = -1;
  if (rc == 0) rc = lp_fbuf(&signer, &spki);
  if (rc == 0) rc = lp_fbuf(&signers, &signer);
  /* The v2 block value is itself a length-prefixed sequence. */
  if (rc == 0) {
    cst_fbuf_t t;
    cst_fbuf_init(&t);
    rc = lp_fbuf(&t, &signers);
    if (rc == 0) {
      cst_fbuf_free(&value);
      value = t;
    } else {
      cst_fbuf_free(&t);
    }
  }
  cst_fbuf_free(&srec);
  cst_fbuf_free(&sigs);
  cst_fbuf_free(&sigs_lp);
  cst_fbuf_free(&signer);
  cst_fbuf_free(&signers);
  cst_fbuf_free(&signers_lp);

  /* APK Signing Block layout, all sizes little-endian:
   *
   *   uint64  size of everything after this field
   *   pair    uint64 len, uint32 id, value          (the v2 block)
   *   pair    uint64 len, uint32 id, zeros          (padding)
   *   uint64  the same size again
   *   16      "APK Sig Block 42"
   *
   * The fixed cost is 8 (size) + 8+4+value (v2 pair) + 8+16 (trailer), i.e.
   * 52 bytes before padding, and `pad_n` counts the padding pair's own length
   * field. Sizing the block so the central directory lands on a 4096-byte
   * boundary matches what zipalign -p produces. */
  size_t block_n = 4096 - (body_n % 4096);
  size_t fixed = 52 + value.len;
  while (block_n < fixed + 4) block_n += 4096;
  size_t pad_n = block_n - fixed;

  cst_fbuf_t block;
  cst_fbuf_init(&block);
  uint64_t bsize = (uint64_t)(block_n - 8);
  cst_fbuf_u64le(&block, bsize);
  cst_fbuf_u64le(&block, (uint64_t)(4 + value.len));
  cst_fbuf_u32le(&block, V2_BLOCK_ID);
  if (cst_fbuf_put(&block, value.p, value.len) != 0) rc = -1;
  cst_fbuf_u64le(&block, (uint64_t)pad_n);
  cst_fbuf_u32le(&block, PADDING_BLOCK_ID);
  for (size_t i = 0; i < pad_n - 4; i++)
    if (cst_fbuf_u8(&block, 0) != 0) rc = -1;
  cst_fbuf_u64le(&block, bsize);
  if (cst_fbuf_put(&block, APK_SIG_BLOCK_MAGIC, APK_SIG_BLOCK_MAGIC_LEN) != 0)
    rc = -1;

  if (rc != 0 || block.len != block_n) {
    snprintf(err, err_sz, "signing block assembly failed");
    cst_fbuf_free(&block);
    rc = -1;
    goto done;
  }

  /* body || block || cd || eocd (with the real central-directory offset). */
  cst_fbuf_t out;
  cst_fbuf_init(&out);
  unsigned char eocd_final[22];
  memcpy(eocd_final, eocd_hashed, sizeof(eocd_final));
  uint32_t cd_off_final = (uint32_t)(body_n + block_n);
  eocd_final[16] = (unsigned char)cd_off_final;
  eocd_final[17] = (unsigned char)(cd_off_final >> 8);
  eocd_final[18] = (unsigned char)(cd_off_final >> 16);
  eocd_final[19] = (unsigned char)(cd_off_final >> 24);

  if (cst_fbuf_put(&out, apk->p, body_n) != 0 ||
      cst_fbuf_put(&out, block.p, block.len) != 0 ||
      cst_fbuf_put(&out, apk->p + body_n, cd_n) != 0 ||
      cst_fbuf_put(&out, eocd_final, sizeof(eocd_final)) != 0) {
    snprintf(err, err_sz, "out of memory");
    cst_fbuf_free(&out);
    cst_fbuf_free(&block);
    goto done;
  }
  cst_fbuf_free(apk);
  *apk = out;
  cst_fbuf_free(&block);

done:
  cst_fbuf_free(&spki);
  cst_fbuf_free(&cert);
  cst_fbuf_free(&value);
  cst_fbuf_free(&rec);
  cst_fbuf_free(&digs);
  cst_fbuf_free(&digs_lp);
  cst_fbuf_free(&certs);
  cst_fbuf_free(&certs_lp);
  cst_fbuf_free(&sd);
  cst_fbuf_free(&attrs);
  return rc;
}

/* ── on-disk key ────────────────────────────────────────────────────── */

#define KEY_MAGIC "CSTFORGK1"
#define KEY_FILE_BYTES                                     \
  (8 + CST_FORGE_RSA_BYTES * 3 + (CST_FORGE_RSA_BYTES / 2) * 5)

static int mkdirs(const char *path) {
  char tmp[1024];
  size_t n = strlen(path);
  if (n == 0 || n >= sizeof(tmp)) return -1;
  memcpy(tmp, path, n + 1);
  for (size_t i = 1; i < n; i++) {
    if (tmp[i] != '/') continue;
    tmp[i] = 0;
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
    tmp[i] = '/';
  }
  if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
  return 0;
}

/** The fields are fixed width, so the file is a flat 1408-byte record. */
int cst_forge_key_load_or_create(const char *forge_root, cst_rsa_key_t *k,
                                 char *err, size_t err_sz) {
  char dummy[128];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!forge_root || !k) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  char dir[1024], path[1200], tmp[1300];
  int n = snprintf(dir, sizeof(dir), "%s/keys", forge_root);
  if (n < 0 || (size_t)n >= sizeof(dir)) {
    snprintf(err, err_sz, "forge root too long");
    return -1;
  }
  n = snprintf(path, sizeof(path), "%s/signer.bin", dir);
  if (n < 0 || (size_t)n >= sizeof(path)) {
    snprintf(err, err_sz, "forge root too long");
    return -1;
  }
  if (mkdirs(dir) != 0) {
    snprintf(err, err_sz, "cannot create %s", dir);
    return -1;
  }

  FILE *f = fopen(path, "rb");
  if (f) {
    unsigned char buf[KEY_FILE_BYTES];
    size_t got = fread(buf, 1, sizeof(buf), f);
    int extra = fgetc(f);
    fclose(f);
    if (got == sizeof(buf) && extra == EOF &&
        memcmp(buf, KEY_MAGIC, 8) == 0) {
      const unsigned char *p = buf + 8;
      memcpy(k->n, p, CST_FORGE_RSA_BYTES);
      p += CST_FORGE_RSA_BYTES;
      memcpy(k->e, p, CST_FORGE_RSA_BYTES);
      p += CST_FORGE_RSA_BYTES;
      memcpy(k->d, p, CST_FORGE_RSA_BYTES);
      p += CST_FORGE_RSA_BYTES;
      memcpy(k->p, p, CST_FORGE_RSA_BYTES / 2);
      p += CST_FORGE_RSA_BYTES / 2;
      memcpy(k->q, p, CST_FORGE_RSA_BYTES / 2);
      p += CST_FORGE_RSA_BYTES / 2;
      memcpy(k->dp, p, CST_FORGE_RSA_BYTES / 2);
      p += CST_FORGE_RSA_BYTES / 2;
      memcpy(k->dq, p, CST_FORGE_RSA_BYTES / 2);
      p += CST_FORGE_RSA_BYTES / 2;
      memcpy(k->qinv, p, CST_FORGE_RSA_BYTES / 2);
      return 0;
    }
    /* Anything else is a corrupt or truncated key: regenerate below. */
  }

  if (cst_forge_rsa_generate(k, NULL, 0, err, err_sz) != 0) return -1;

  unsigned char buf[KEY_FILE_BYTES];
  memcpy(buf, KEY_MAGIC, 8);
  unsigned char *p = buf + 8;
  memcpy(p, k->n, CST_FORGE_RSA_BYTES);
  p += CST_FORGE_RSA_BYTES;
  memcpy(p, k->e, CST_FORGE_RSA_BYTES);
  p += CST_FORGE_RSA_BYTES;
  memcpy(p, k->d, CST_FORGE_RSA_BYTES);
  p += CST_FORGE_RSA_BYTES;
  memcpy(p, k->p, CST_FORGE_RSA_BYTES / 2);
  p += CST_FORGE_RSA_BYTES / 2;
  memcpy(p, k->q, CST_FORGE_RSA_BYTES / 2);
  p += CST_FORGE_RSA_BYTES / 2;
  memcpy(p, k->dp, CST_FORGE_RSA_BYTES / 2);
  p += CST_FORGE_RSA_BYTES / 2;
  memcpy(p, k->dq, CST_FORGE_RSA_BYTES / 2);
  p += CST_FORGE_RSA_BYTES / 2;
  memcpy(p, k->qinv, CST_FORGE_RSA_BYTES / 2);

  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  f = fopen(tmp, "wb");
  if (!f) {
    snprintf(err, err_sz, "cannot write %s", tmp);
    return -1;
  }
  size_t put = fwrite(buf, 1, sizeof(buf), f);
  if (fclose(f) != 0 || put != sizeof(buf)) {
    remove(tmp);
    snprintf(err, err_sz, "cannot write %s", tmp);
    return -1;
  }
  if (rename(tmp, path) != 0) {
    remove(tmp);
    snprintf(err, err_sz, "cannot rename %s", tmp);
    return -1;
  }
  return 0;
}
