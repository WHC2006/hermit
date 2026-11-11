/* Reference answers for bench/cases.jsonl.
 *
 * Every solver is written twice: fast here, and naively in brute.py.  Both
 * take a scale factor K; at K the problem shrinks to something brute force can
 * verify.  At K=1 the printed numbers are the ground truth the agents are
 * scored against.
 *
 *   gcc -O2 -o ref ref.c -lm && ./ref > gold.csv
 *   ./ref 400 > a.csv && python3 brute.py 400 > b.csv && diff a.csv b.csv
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

typedef unsigned long long u64;
typedef long long i64;
typedef __int128 i128;

#define P 1000000007ULL
#define PM1 1000000006ULL

static i64 K = 1;                       /* scale divisor */
static i64 div_k(i64 n) { i64 v = n / K; return v < 2 ? 2 : v; }

static u64 powmod(u64 b, u64 e, u64 m) {
    u64 r = 1; b %= m;
    while (e) { if (e & 1) r = (u64)((i128)r * b % m); b = (u64)((i128)b * b % m); e >>= 1; }
    return r;
}

/* exact integer square / cube root, correcting a floating first guess */
static u64 isqrt_u(u64 n) {
    u64 r = (u64)sqrtl((long double)n);
    while (r > 0 && (i128)r * r > n) r--;
    while ((i128)(r + 1) * (r + 1) <= n) r++;
    return r;
}
static u64 __attribute__((unused)) icbrt_u(u64 n) {
    u64 r = (u64)cbrtl((long double)n);
    while (r > 0 && (i128)r * r * r > n) r--;
    while ((i128)(r + 1) * (r + 1) * (r + 1) <= n) r++;
    return r;
}

/* ------------------------- prime sieve with pi[] ------------------------- */
static int *primes; static int np;
static int *pi_small; static int pi_n;      /* pi for x <= pi_n */

static void primes_upto(int n) {
    char *c = calloc((size_t)n + 1, 1);
    primes = malloc(sizeof(int) * ((size_t)n / 5 + 64));
    pi_small = calloc((size_t)n + 1, sizeof(int));
    np = 0;
    for (int i = 2; i <= n; i++) {
        if (!c[i]) { primes[np++] = i; for (i64 j = (i64)i * i; j <= n; j += i) c[j] = 1; }
        pi_small[i] = np;
    }
    pi_n = n;
    free(c);
}
static int pi_le(int x) { return x <= pi_n ? pi_small[x] : -1; }

/* ------------------------------ P01..P20 -------------------------------- */

/* P01: sum_{n<=N} phi(n) mod 1e9+7 */
static u64 p01(void) {
    i64 N = div_k(10000000);
    unsigned *phi = malloc(sizeof(unsigned) * (size_t)(N + 1));
    for (i64 i = 0; i <= N; i++) phi[i] = (unsigned)i;
    for (i64 i = 2; i <= N; i++)
        if (phi[i] == (unsigned)i)
            for (i64 j = i; j <= N; j += i) phi[j] -= phi[j] / (unsigned)i;
    u64 s = 0;
    for (i64 i = 1; i <= N; i++) s = (s + phi[i]) % P;
    free(phi);
    return s;
}

/* P02: count squarefree n <= N */
static u64 p02(void) {
    i64 N = div_k(100000000);
    char *sq = calloc((size_t)N + 1, 1);
    for (i64 d = 2; d * d <= N; d++)
        for (i64 j = d * d; j <= N; j += d * d) sq[j] = 1;
    u64 c = 0;
    for (i64 i = 1; i <= N; i++) c += !sq[i];
    free(sq);
    return c;
}

/* P03: sum_{n<=N} Omega(n) with multiplicity */
static u64 p03(void) {
    i64 N = div_k(10000000);
    unsigned char *om = calloc((size_t)N + 1, 1);
    for (i64 p = 2; p <= N; p++)
        if (!om[p])
            for (i64 q = p; q <= N; q *= p)
                for (i64 m = q; m <= N; m += q) om[m]++;
    u64 s = 0;
    for (i64 i = 2; i <= N; i++) s += om[i];
    free(om);
    return (u64)(i64)s;   /* can be re-signed by the caller if needed */
}

/* P04: Mertens M(N) = sum mu(n) */
static i64 p04(void) {
    i64 N = div_k(1000000);
    signed char *mu = malloc((size_t)N + 1);
    char *c = calloc((size_t)N + 1, 1);
    for (i64 i = 1; i <= N; i++) mu[i] = 1;
    for (i64 i = 2; i <= N; i++)
        if (!c[i]) {
            for (i64 j = i; j <= N; j += i) { c[j] = 1; mu[j] = (signed char)-mu[j]; }
            if (i * i <= N)
                for (i64 j = i * i; j <= N; j += i * i) mu[j] = 0;
        }
    i64 s = 0;
    for (i64 i = 1; i <= N; i++) s += mu[i];
    free(mu); free(c);
    return s;
}

/* P05: F(n) mod 1e9+7 by fast doubling */
static void fib2(u64 n, u64 *fa, u64 *fb) {
    if (n == 0) { *fa = 0; *fb = 1; return; }
    u64 a, b; fib2(n >> 1, &a, &b);
    u64 two_b = (2 * b) % P;
    u64 c = (u64)((i128)a * ((two_b + P - a) % P) % P);
    u64 d = (u64)(((i128)a * a + (i128)b * b) % P);
    if (n & 1) { *fa = d; *fb = (c + d) % P; } else { *fa = c; *fb = d; }
}
static u64 p05(void) {
    u64 n = 1000000000000000000ULL / (u64)K; if (!n) n = 1;
    u64 a, b; fib2(n, &a, &b);
    return a;
}

/* P06: length-N binary strings with no "000", mod 1e9+7 */
static void matmul(u64 out[3][3], u64 a[3][3], u64 b[3][3]) {
    u64 t[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            i128 s = 0;
            for (int k = 0; k < 3; k++) s += (i128)a[i][k] * b[k][j];
            t[i][j] = (u64)(s % P);
        }
    memcpy(out, t, sizeof t);
}
static u64 p06(void) {
    u64 N = 1000000000000000000ULL / (u64)K; if (!N) N = 1;
    if (N == 1) return 2;
    if (N == 2) return 4;
    u64 M[3][3] = {{1,1,1},{1,0,0},{0,1,0}};
    u64 R[3][3] = {{1,0,0},{0,1,0},{0,0,1}};
    u64 e = N - 2;
    while (e) { if (e & 1) matmul(R, R, M); matmul(M, M, M); e >>= 1; }
    /* [a_2, a_1, a_0] = [4, 2, 1] */
    u64 v[3] = {4, 2, 1};
    u64 s = 0;
    for (int k = 0; k < 3; k++) s = (s + (u64)((i128)R[0][k] * v[k] % P)) % P;
    return s;
}

/* P07: C(n, k) mod 1e9+7 by Lucas */
static u64 choose_small(i64 n, i64 k) {
    if (k < 0 || k > n) return 0;
    if (k > n - k) k = n - k;
    u64 num = 1, den = 1;
    for (i64 i = 0; i < k; i++) {
        num = (u64)((i128)num * ((n - i) % (i64)P) % P);
        den = (u64)((i128)den * ((i + 1) % (i64)P) % P);
    }
    return (u64)((i128)num * powmod(den, P - 2, P) % P);
}
static u64 p07(void) {
    i64 n = 1000000000000000000LL / K;
    i64 k = 2000000020LL / K;
    if (!n) n = 100;
    if (k > n) k = n / 3;
    u64 r = 1;
    while (n || k) {
        r = (u64)((i128)r * choose_small(n % (i64)P, k % (i64)P) % P);
        n /= (i64)P; k /= (i64)P;
    }
    return r;
}

/* P08: least x >= 0 with 2^x = 12345 (mod 1e9+7), baby-step giant-step */
typedef struct { u64 v; u64 j; } ent;
static int cmp_ent(const void *a, const void *b) {
    const ent *x = a, *y = b;
    return x->v < y->v ? -1 : x->v > y->v ? 1 : (x->j < y->j ? -1 : x->j > y->j);
}
/* bsearch needs a comparator that ignores the tie-break field, otherwise a
 * lookup key with j=0 never matches an entry whose j != 0. */
static int cmp_val(const void *a, const void *b) {
    const ent *x = a, *y = b;
    return x->v < y->v ? -1 : x->v > y->v ? 1 : 0;
}
static u64 p08(void) {
    (void)0;
    u64 target = 12345, g = 2;
    u64 m = isqrt_u(PM1) + 1;                 /* ceil(sqrt(p-1)) */
    ent *tab = malloc(sizeof(ent) * (size_t)(m + 1));
    u64 e = 1;
    for (u64 j = 0; j < m; j++) { tab[j].v = e; tab[j].j = j; e = (u64)((i128)e * g % P); }
    qsort(tab, (size_t)m, sizeof(ent), cmp_ent);
    u64 step = powmod(g, m, P);
    u64 inv = powmod(step, P - 2, P);
    u64 gamma = target;
    u64 ans = 0;
    int found = 0;
    for (u64 i = 0; i <= m && !found; i++) {
        ent key = { gamma, 0 };
        ent *hit = bsearch(&key, tab, (size_t)m, sizeof(ent), cmp_val);
        if (hit) {
            ans = i * m + hit->j;             /* may be >= p-1? no: x < p-1 */
            found = 1;
        }
        gamma = (u64)((i128)gamma * inv % P);
    }
    free(tab);
    return found ? ans : (u64)-1;
}

/* P09: least x > 1 with x^2 - D y^2 = 1, D = 1009 */
static u64 p09(void) {
    const i64 D = 1009;
    i64 a0 = (i64)isqrt_u((u64)D);
    i64 m = 0, d = 1, a = a0;
    i128 hm1 = 1, hm2 = 0, km1 = 0, km2 = 1;   /* h_{-1}, h_{-2} */
    for (int guard = 0; guard < 100000; guard++) {
        i128 h = (i128)a * hm1 + hm2;
        i128 k = (i128)a * km1 + km2;
        if (h * h - (i128)D * k * k == 1) return (u64)h;
        m = d * a - m;
        d = (D - m * m) / d;
        a = (a0 + m) / d;
        hm2 = hm1; hm1 = h; km2 = km1; km1 = k;
    }
    return 0;
}

/* P10: sum_{n<=N} floor(n*sqrt(2)) = isqrt(2 n^2) */
static u64 p10(void) {
    i64 N = div_k(1000000);
    u64 s = 0;
    for (i64 n = 1; n <= N; n++) s += isqrt_u((u64)2 * (u64)n * (u64)n);
    return s;
}

/* P11: count n <= N with d(n) = 8 */
static u64 p11(void) {
    u64 N = (u64)div_k(10000000);
    /* p^7 */
    u64 c = 0;
    for (int i = 0; i < np; i++) {
        u64 p7 = 1;
        for (int t = 0; t < 7; t++) p7 *= (u64)primes[i];
        if (p7 <= N) c++; else break;
    }
    /* p^3 q, q prime, q != p */
    for (int i = 0; i < np; i++) {
        u64 p = (u64)primes[i];
        if (p * p * p > N) break;
        u64 qmax = N / (p * p * p);
        if (qmax >= 2) {
            i64 cnt = pi_le((int)qmax);
            if (qmax >= p) cnt -= 1;
            c += (u64)(cnt < 0 ? 0 : cnt);
        }
    }
    /* p q r with p < q < r */
    for (int i = 0; i < np; i++) {
        u64 p = (u64)primes[i];
        if (p * p * p > N) break;
        for (int j = i + 1; j < np; j++) {
            u64 q = (u64)primes[j];
            if (p * q * q > N) break;
            u64 rmax = N / (p * q);
            if (rmax > 2) {
                i64 cnt = pi_le((int)rmax) - pi_le((int)q);
                if (cnt > 0) c += (u64)cnt;
            }
        }
    }
    return c;
}

/* P12: count n <= N with Omega(n) = 2 */
static u64 p12(void) {
    i64 N = div_k(10000000);
    unsigned char *om = calloc((size_t)N + 1, 1);
    for (i64 p = 2; p <= N; p++)
        if (!om[p])
            for (i64 q = p; q <= N; q *= p)
                for (i64 m = q; m <= N; m += q) om[m]++;
    u64 c = 0;
    for (i64 i = 2; i <= N; i++) if (om[i] == 2) c++;
    free(om);
    return c;
}

/* P13: multiplicative order of 10 mod 1e9+7 */
static u64 p13(void) {
    u64 n = PM1, ord = PM1;
    for (u64 q = 2; q * q <= n; q++)
        if (n % q == 0) {
            while (n % q == 0) n /= q;
            while (ord % q == 0 && powmod(10, ord / q, P) == 1) ord /= q;
        }
    if (n > 1)
        while (ord % n == 0 && powmod(10, ord / n, P) == 1) ord /= n;
    return ord;
}

/* P14: floor(1e6 * y(4)) for y' = x^2 sin y / (1+y^2), y(0)=1 (RK4) */
static long double p14_at(long steps) {
    long double x = 0, y = 1, h = 4.0L / (long double)steps;
    for (long i = 0; i < steps; i++) {
        long double k1 = x * x * sinl(y) / (1 + y * y);
        long double xh = x + h / 2, y2 = y + h / 2 * k1;
        long double k2 = xh * xh * sinl(y2) / (1 + y2 * y2);
        long double y3 = y + h / 2 * k2;
        long double k3 = xh * xh * sinl(y3) / (1 + y3 * y3);
        long double x1 = x + h, y4 = y + h * k3;
        long double k4 = x1 * x1 * sinl(y4) / (1 + y4 * y4);
        y += h / 6 * (k1 + 2 * k2 + 2 * k3 + k4);
        x = x1;
    }
    return y;
}
static u64 p14(void) {
    long base = (long)(4000000 / K); if (base < 100) base = 100;
    long double a = p14_at(base), b = p14_at(base * 2);
    if (fabsl(a - b) > 1e-9L) fprintf(stderr, "P14 not converged: %.3Le\n", a - b);
    return (u64)floorl(a * 1e6L);
}

/* P15: floor(1e9 * int_0^1 sin(x^2) e^x dx) by adaptive Simpson */
static long double f15(long double x) { return sinl(x * x) * expl(x); }
static long double simp3(long double a, long double b, long double fa, long double fm, long double fb) {
    return (b - a) / 6 * (fa + 4 * fm + fb);
}
static long double adapt(long double a, long double b, long double fa, long double fm, long double fb,
                         long double whole, long double eps, int depth) {
    long double m = (a + b) / 2, lm = (a + m) / 2, rm = (m + b) / 2;
    long double flm = f15(lm), frm = f15(rm);
    long double l = simp3(a, m, fa, flm, fm), r = simp3(m, b, fm, frm, fb);
    if (depth <= 0 || fabsl(l + r - whole) <= 15 * eps) return l + r + (l + r - whole) / 15;
    return adapt(a, m, fa, flm, fm, l, eps / 2, depth - 1) +
           adapt(m, b, fm, frm, fb, r, eps / 2, depth - 1);
}
static long double simpson_all(long double eps) {
    long double a = 0, b = 1, fa = f15(a), fb = f15(b), m = 0.5L, fm = f15(m);
    return adapt(a, b, fa, fm, fb, simp3(a, b, fa, fm, fb), eps, 60);
}
static u64 p15(void) {
    long double a = simpson_all(1e-18L), b = simpson_all(1e-20L);
    if (fabsl(a - b) > 1e-9L) fprintf(stderr, "P15 not converged: %.3Le\n", a - b);
    return (u64)floorl(a * 1e9L);
}

/* P16: denominator of the best rational approximation to sqrt(3) with q <= Q.
 * The best approximations are exactly the convergent and semiconvergent
 * denominators, so walk the continued fraction of sqrt(3) = [1; 1,2,1,2,...]
 * and try every t in 1..a_k for each partial quotient a_k.  The winner is
 * decided in integers: |p/q - s| is monotone in |p^2-3q^2|/q^2, compared with
 * __int128 so no floating point can pick the wrong one. */
static u64 p16(void) {
    i64 Q = 1000000 / K; if (Q < 10) Q = 10;
    i64 pm1 = 1, pm2 = 0, qm1 = 0, qm2 = 1;   /* p_{-1}/q_{-1}, p_{-2}/q_{-2} */
    i64 bestp = 1, bestq = 1;                 /* 1/1 */
    for (int k = 0; k < 200; k++) {
        i64 a = (k == 0 || k % 2 == 1) ? 1 : 2;   /* [1; 1,2,1,2,...] */
        for (i64 t = 1; t <= a; t++) {
            i64 p = t * pm1 + pm2, q = t * qm1 + qm2;
            if (q > Q) break;
            i128 e1 = (i128)p * p - (i128)3 * q * q;
            i128 e2 = (i128)bestp * bestp - (i128)3 * bestq * bestq;
            if (e1 < 0) e1 = -e1;
            if (e2 < 0) e2 = -e2;
            if (e1 * (i128)bestq * bestq < e2 * (i128)q * q) { bestp = p; bestq = q; }
        }
        i64 p = a * pm1 + pm2, q = a * qm1 + qm2;
        if (q > Q) break;
        pm2 = pm1; pm1 = p; qm2 = qm1; qm1 = q;
    }
    (void)bestp;
    return (u64)bestq;
}

/* P17: digit sum of 2^n */
static u64 p17(void) {
    i64 n = 1000000 / K; if (n < 1) n = 1;
    size_t cap = (size_t)(n / 6) + 64, len = 1;
    unsigned *d = calloc(cap, sizeof(unsigned));   /* base 1e9, little endian */
    d[0] = 1;
    for (i64 i = 0; i < n; i++) {
        unsigned carry = 0;
        for (size_t j = 0; j < len; j++) {
            unsigned long long v = (unsigned long long)d[j] * 2 + carry;
            d[j] = (unsigned)(v % 1000000000ULL);
            carry = (unsigned)(v / 1000000000ULL);
        }
        if (carry) d[len++] = carry;
    }
    u64 s = 0;
    for (size_t j = 0; j < len; j++) {
        unsigned v = d[j];
        for (int t = 0; t < 9; t++) { s += v % 10; v /= 10; }
    }
    free(d);
    return s;
}

/* P18: pi(N) by a plain odd-only bit sieve (slow on purpose, no Lehmer) */
static u64 p18(void) {
    u64 N = (u64)div_k(1000000000);
    if (N < 2) return 0;
    u64 half = N / 2;                       /* bit i <-> number 2i+1 */
    unsigned char *c = calloc((size_t)(half / 8) + 2, 1);
#define BIT(i) (c[(i) >> 3] & (unsigned char)(1u << ((i) & 7)))
#define SETB(i) (c[(i) >> 3] |= (unsigned char)(1u << ((i) & 7)))
    u64 cnt = 1;                            /* the prime 2 */
    for (u64 i = 1; 2 * i + 1 <= N; i++) {
        if (!BIT(i)) {
            u64 p = 2 * i + 1;
            cnt++;
            for (u64 j = (p * p) / 2; p * p <= N && j <= half; j += p) SETB(j);
        }
    }
    free(c);
#undef BIT
#undef SETB
    return cnt;
}

/* P19: sum_{n<=N} gcd(n, N), N = 1e6 */
static i64 p19(void) {
    i64 N = div_k(1000000);
    i64 s = 0;
    for (i64 d = 1; d <= N; d++)
        if (N % d == 0) {
            i64 m = N / d, ph = m;
            for (i64 q = 2; q * q <= m; q++)
                if (m % q == 0) { while (m % q == 0) m /= q; ph -= ph / q; }
            if (m > 1) ph -= ph / m;
            s += d * ph;
        }
    return s;
}

/* P20: sum_{n<=N} 2^Omega(n) mod 1e9+7 */
static u64 p20(void) {
    i64 N = div_k(10000000);
    unsigned char *om = calloc((size_t)N + 1, 1);
    for (i64 p = 2; p <= N; p++)
        if (!om[p])
            for (i64 q = p; q <= N; q *= p)
                for (i64 m = q; m <= N; m += q) om[m]++;
    u64 pw[64]; pw[0] = 1;
    for (int i = 1; i < 64; i++) pw[i] = pw[i - 1] * 2 % P;
    u64 s = 0;
    for (i64 i = 1; i <= N; i++) s = (s + pw[om[i]]) % P;
    free(om);
    return s;
}

/* P21: sum_{n<=N} sigma(n) mod 1e9+7 */
static u64 p21(void) {
    i64 N = div_k(1000000);
    unsigned long long s = 0;
    for (i64 d = 1; d <= N; d++) s += (u64)(d * (N / d));
    return (u64)(s % P);
}

/* P22: count partitions p(n) of n = 2000, mod 1e9+7 */
static u64 p22(void) {
    i64 N = div_k(2000);
    u64 *dp = calloc((size_t)N + 1, sizeof(u64));
    dp[0] = 1;
    for (i64 part = 1; part <= N; part++)
        for (i64 t = part; t <= N; t++) dp[t] = (dp[t] + dp[t - part]) % P;
    u64 r = dp[N];
    free(dp);
    return r;
}

int main(int argc, char **argv) {
    if (argc > 1) K = atoll(argv[1]);
    if (getenv("BENCH_SCALE")) K = atoll(getenv("BENCH_SCALE"));
    if (K < 1) K = 1;
    primes_upto(10000000);
    printf("P01,%llu\n", (u64)p01());
    printf("P02,%llu\n", (u64)p02());
    printf("P03,%llu\n", (u64)p03());
    printf("P04,%lld\n", (i64)p04());
    printf("P05,%llu\n", (u64)p05());
    printf("P06,%llu\n", (u64)p06());
    printf("P07,%llu\n", (u64)p07());
    printf("P08,%llu\n", (u64)p08());
    printf("P09,%llu\n", (u64)p09());
    printf("P10,%llu\n", (u64)p10());
    printf("P11,%llu\n", (u64)p11());
    printf("P12,%llu\n", (u64)p12());
    printf("P13,%llu\n", (u64)p13());
    printf("P14,%llu\n", (u64)p14());
    printf("P15,%llu\n", (u64)p15());
    printf("P16,%llu\n", (u64)p16());
    printf("P17,%llu\n", (u64)p17());
    printf("P18,%llu\n", (u64)p18());
    printf("P19,%lld\n", (i64)p19());
    printf("P20,%llu\n", (u64)p20());
    printf("P21,%llu\n", (u64)p21());
    printf("P22,%llu\n", (u64)p22());
    return 0;
}
