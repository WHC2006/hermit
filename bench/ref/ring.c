/* Reference answer for P23 "parity-inverting ring".
 *
 *   gcc -O2 -o ring ring.c && ./ring            # N = 1e9
 *   ./ring 200000 200000                        # small N for cross-checks
 *
 * Bulb i ends lit iff an odd number of the active steps divide i.  With
 * N = 1e9 a byte-per-bulb array is 1 GB, so the reference flips bits in a
 * packed bitset: 125 MB and sum_{d active} N/d = 1.33e9 bit flips.
 *
 * When N is small enough the same program also runs a naive divisor count and
 * asserts the two agree, so the packed version is never trusted on its own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

typedef uint64_t u64;
typedef int64_t i64;
typedef __int128 i128;

#define OUTMOD 1000000007ULL
#define DMAX 10000

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* --------- the step sequence, folded to "this d is used an odd number of times" */
static int build_active(int M, int *act) {
    memset(act, 0, sizeof(int) * (DMAX + 1));
    int *d = malloc(sizeof(int) * (size_t)(M + 1));
    d[1] = 2;
    if (M >= 2) d[2] = 3;
    /* An odd count of flips is what matters, so toggle rather than add. */
    act[2] ^= 1;
    if (M >= 2) act[3] ^= 1;
    for (int k = 3; k <= M; k++) {
        d[k] = (d[k - 1] + 2 * d[k - 2]) % DMAX + 1;
        act[d[k]] ^= 1;
    }
    free(d);
    int n = 0;
    for (int i = 1; i <= DMAX; i++) if (act[i]) n++;
    return n;
}

/* ------------------------------- packed bitset ------------------------------ */
static i128 solve_bitset(u64 N, const int *D, int nD, double *secs) {
    size_t nw = (size_t)((N + 63) / 64);
    u64 *bits = calloc(nw, sizeof(u64));
    if (!bits) { fprintf(stderr, "oom for %zu words\n", nw); exit(1); }
    double t0 = now();
    for (int di = 0; di < nD; di++) {
        u64 d = (u64)D[di];
        for (u64 j = d; j < N; j += d) bits[j >> 6] ^= 1ULL << (j & 63);
    }
    double t1 = now();
    i128 sum = 0;
    for (size_t w = 0; w < nw; w++) {
        u64 v = bits[w];
        while (v) {
            int b = __builtin_ctzll(v);
            u64 idx = (u64)w * 64 + (u64)b;
            if (idx < N) sum += (i128)idx;
            v &= v - 1;
        }
    }
    double t2 = now();
    free(bits);
    if (secs) secs[0] = t1 - t0, secs[1] = t2 - t1;
    return sum;
}

/* ------------------------------ naive, byte per bulb ------------------------ */
static i128 solve_naive(u64 N, const int *D, int nD) {
    unsigned char *lit = calloc((size_t)N, 1);
    if (!lit) { fprintf(stderr, "oom naive\n"); exit(1); }
    for (int di = 0; di < nD; di++) {
        u64 d = (u64)D[di];
        for (u64 j = d; j < N; j += d) lit[j] ^= 1;
    }
    i128 sum = 0;
    for (u64 i = 0; i < N; i++) if (lit[i]) sum += (i128)i;
    free(lit);
    return sum;
}

/* to stderr: stdout carries the answer and nothing else */
static void eprint_i128(i128 v) {
    if (v == 0) { fputs("0", stderr); return; }
    char buf[64];
    int n = 0;
    while (v) { buf[n++] = (char)('0' + (int)(v % 10)); v /= 10; }
    while (n) fputc(buf[--n], stderr);
}

int main(int argc, char **argv) {
    u64 N = argc > 1 ? strtoull(argv[1], NULL, 10) : 1000000000ULL;
    int M = argc > 2 ? atoi(argv[2]) : 200000;

    int act[DMAX + 1];
    int nD = build_active(M, act);
    int *D = malloc(sizeof(int) * (size_t)DMAX);
    int nd = 0;
    for (int i = 1; i <= DMAX; i++) if (act[i]) D[nd++] = i;
    (void)nD;

    u64 work = 0;
    for (int i = 0; i < nd; i++) work += N / (u64)D[i];
    fprintf(stderr, "N=%llu M=%d distinct-active-d=%d work=%llu bit flips\n",
            (unsigned long long)N, M, nd, (unsigned long long)work);

    double secs[2] = {0, 0};
    i128 s = solve_bitset(N, D, nd, secs);
    fprintf(stderr, "bitset: flip %.2fs, collect %.2fs\n", secs[0], secs[1]);

    int ok = 1;
    if (N <= 300000) {
        i128 n2 = solve_naive(N, D, nd);
        ok = (n2 == s);
        fprintf(stderr, "naive says ");
        eprint_i128(n2);
        fprintf(stderr, " -> %s\n", ok ? "agree" : "DISAGREE");
    }

    printf("%lld\n", (long long)((s % (i128)OUTMOD + (i128)OUTMOD) % (i128)OUTMOD));
    if (!ok) return 1;
    free(D);
    return 0;
}
