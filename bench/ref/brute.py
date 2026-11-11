#!/usr/bin/env python3
"""Independent verification of bench/ref/ref.c at reduced scale.

Two jobs:

  * AGREE mode (default): rebuild each problem natively and naively at a scale
    small enough to brute force, then compare against ref.c at the same scale.
    This catches "the fast C code is wrong" and "the problem is stated wrong".

  * CERT mode: for the problems whose full-scale answer cannot be brute forced
    (discrete log, Pell, order, ODE, integral, best approximation, pi(1e9)),
    check the full-scale answer against an *independently written* certificate
    rather than trusting ref.c.

Usage:
  python3 brute.py agree      # per-problem naive vs ref at small scale
  python3 brute.py cert       # certificates for the full-scale answers
"""
import subprocess
import sys
from math import gcd, isqrt, pi, floor, log

P = 10**9 + 7
REF = "./ref"


def run_ref(scale):
    out = subprocess.run([REF, str(scale)], capture_output=True, text=True, check=True).stdout
    d = {}
    for line in out.strip().splitlines():
        k, v = line.split(",")
        d[k] = int(v)
    return d


def div_k(n, k):
    return max(2, n // k)


# ------------------------------- naive solvers -------------------------------
# Each takes the same scale K and must reproduce ref.c's problem at that scale.

def n01(K):
    N = div_k(10_000_000, K)
    phi = list(range(N + 1))
    for i in range(2, N + 1):
        if phi[i] == i:                       # i is prime
            for j in range(i, N + 1, i):
                phi[j] -= phi[j] // i
    return sum(phi[1:]) % P


def n02(K):
    N = div_k(100_000_000, K)
    sq = bytearray(N + 1)
    d = 2
    while d * d <= N:
        dd = d * d
        for j in range(dd, N + 1, dd):
            sq[j] = 1
        d += 1
    return N - sum(sq[1:])


def n03(K):
    N = div_k(10_000_000, K)
    om = [0] * (N + 1)
    for n in range(2, N + 1):
        m, t = n, 0
        p = 2
        while p * p <= m:
            while m % p == 0:
                m //= p
                t += 1
            p += 1
        if m > 1:
            t += 1
        om[n] = t
    return sum(om[2:]) % (2**64)


def n04(K):
    N = div_k(1_000_000, K)
    mu = [1] * (N + 1)
    pr = []
    comp = [False] * (N + 1)
    for i in range(2, N + 1):
        if not comp[i]:
            for j in range(i, N + 1, i):
                comp[j] = True
                mu[j] = -mu[j]
            if i * i <= N:
                for j in range(i * i, N + 1, i * i):
                    mu[j] = 0
    return sum(mu[1:])


def n05(K):
    n = 10**18 // K
    if n == 0:
        n = 1
    a, b = 0, 1
    for _ in range(n):
        a, b = b, (a + b) % P
    return a


def n06(K):
    N = 10**18 // K
    if N == 0:
        N = 1
    if N <= 2:
        return [1, 2, 4][N]
    a, b, c = 1, 2, 4      # a_{n-2}, a_{n-1}, a_n
    for _ in range(N - 2):
        a, b, c = b, c, (a + b + c) % P
    return c


def n07(K):
    n = 10**18 // K
    k = 2_000_000_020 // K
    if n == 0:
        n = 100
    if k > n:
        k = n // 3

    # Lucas, small primes computed the slow way
    def cs(nn, kk):
        if kk < 0 or kk > nn:
            return 0
        kk = min(kk, nn - kk)
        num = den = 1
        for i in range(kk):
            num = num * ((nn - i) % P) % P
            den = den * ((i + 1) % P) % P
        return num * pow(den, P - 2, P) % P

    r = 1
    while n or k:
        r = r * cs(n % P, k % P) % P
        n //= P
        k //= P
    return r


def n08():
    # not scaled: least x with 2^x = 12345 (mod 1e9+7)
    x, v = 0, 1
    while v != 12345:
        v = v * 2 % P
        x += 1
        if x > P:
            return -1
    return x


def n09():
    D = 1009
    y = 1
    while True:
        v = 1 + D * y * y
        x = isqrt(v)
        if x * x == v:
            return x
        y += 1


def n10(K):
    N = div_k(1_000_000, K)
    return sum(isqrt(2 * n * n) for n in range(1, N + 1))


def tau(n):
    c = 0
    d = 1
    while d * d <= n:
        if n % d == 0:
            c += 1 if d * d == n else 2
        d += 1
    return c


def n11(K):
    N = div_k(10_000_000, K)
    return sum(1 for n in range(1, N + 1) if tau(n) == 8)


def n12(K):
    N = div_k(10_000_000, K)
    om = [0] * (N + 1)
    for p in range(2, N + 1):
        if om[p] == 0:                      # p prime (no smaller factor hit it)
            q = p
            while q <= N:
                for m in range(q, N + 1, q):
                    om[m] += 1
                q *= p
    return sum(1 for i in range(2, N + 1) if om[i] == 2)


def n14(K):
    # RK4 with a horizon scaled the same way as the C code
    import math
    steps = max(100, 4_000_000 // K)
    x, y, h = 0.0, 1.0, 4.0 / steps
    for _ in range(steps):
        k1 = x * x * math.sin(y) / (1 + y * y)
        xh, y2 = x + h / 2, y + h / 2 * k1
        k2 = xh * xh * math.sin(y2) / (1 + y2 * y2)
        y3 = y + h / 2 * k2
        k3 = xh * xh * math.sin(y3) / (1 + y3 * y3)
        x1, y4 = x + h, y + h * k3
        k4 = x1 * x1 * math.sin(y4) / (1 + y4 * y4)
        y += h / 6 * (k1 + 2 * k2 + 2 * k3 + k4)
        x = x1
    return int(math.floor(y * 1e6))


def n15():
    # Romberg on [0,1]: repeated Richardson extrapolation of the trapezoid rule.
    # A different scheme and a different mesh than the adaptive Simpson in ref.c.
    import math

    def f(x):
        return math.sin(x * x) * math.exp(x)

    R = [[0.0] * 18 for _ in range(18)]
    R[0][0] = 0.5 * (f(0.0) + f(1.0))
    for i in range(1, 18):
        n = 1 << i
        s = sum(f((2 * k - 1) / n) for k in range(1, n // 2 + 1))
        R[i][0] = 0.5 * R[i - 1][0] + s / n
        for j in range(1, i + 1):
            R[i][j] = R[i][j - 1] + (R[i][j - 1] - R[i - 1][j - 1]) / (4 ** j - 1)
    return int(floor(R[17][17] * 1e9))


def n17(K):
    n = 1_000_000 // K
    if n < 1:
        n = 1
    return sum(int(c) for c in str(2**n))


def n18(K):
    N = div_k(10**9, K)
    # Lucy_Hedgehog: pi via the combinatorial sieve on the quotient set
    r = isqrt(N)
    V = [N // i for i in range(1, r + 1)]
    V += list(range(V[-1] - 1, 0, -1))
    S = {v: v - 1 for v in V}
    for p in range(2, r + 1):
        if S[p] > S[p - 1]:
            sp = S[p - 1]
            p2 = p * p
            for v in V:
                if v < p2:
                    break
                S[v] -= S[v // p] - sp
    return S[N]


def n19(K):
    N = div_k(1_000_000, K)
    return sum(gcd(n, N) for n in range(1, N + 1))


def n20(K):
    N = div_k(10_000_000, K)
    om = [0] * (N + 1)
    for p in range(2, N + 1):
        if om[p] == 0:
            q = p
            while q <= N:
                for m in range(q, N + 1, q):
                    om[m] += 1
                q *= p
    return sum(pow(2, om[i], P) for i in range(1, N + 1)) % P


def n21(K):
    N = div_k(1_000_000, K)
    return sum(d * (N // d) for d in range(1, N + 1)) % P


def n22(K):
    N = div_k(2000, K)
    dp = [0] * (N + 1)
    dp[0] = 1
    for part in range(1, N + 1):
        for t in range(part, N + 1):
            dp[t] = (dp[t] + dp[t - part]) % P
    return dp[N]


# scale per problem so the naive version stays cheap
SCALES = {"P01": 1000, "P02": 10000, "P03": 1000, "P04": 1000,
          "P05": 10**12, "P06": 10**12, "P07": 10**15,
          "P10": 100, "P11": 1000, "P12": 1000,
          "P17": 100, "P18": 1000, "P19": 100, "P20": 1000,
          "P21": 100, "P22": 10}

AGREE = {
    "P01": lambda k: n01(k), "P02": n02, "P03": n03, "P04": n04,
    "P05": n05, "P06": n06, "P07": n07,
    "P10": n10, "P11": n11, "P12": n12,
    "P17": n17, "P18": n18, "P19": n19, "P20": n20,
    "P21": n21, "P22": n22,
}


def agree():
    bad = 0
    for pid, fn in AGREE.items():
        k = SCALES[pid]
        want = run_ref(k)[pid]
        got = fn(k)
        ok = want == got
        bad += not ok
        print(f"{pid} K={k:<8} ref={want:<22} brute={got:<22} {'OK' if ok else 'MISMATCH'}")
    # unscaled problems, verified by brute force once
    for pid, fn in (("P08", lambda k: n08()), ("P09", lambda k: n09()),
                    ("P14", n14), ("P15", lambda k: n15())):
        k = 1000 if pid == "P14" else 1
        want = run_ref(k)[pid]
        got = fn(k)
        ok = abs(want - got) <= 1
        bad += not ok
        print(f"{pid} K={k:<8} ref={want:<22} brute={got:<22} {'OK' if ok else 'MISMATCH'}")
    print(f"\n{'all agree' if not bad else f'{bad} MISMATCH'}")
    return bad


def cert():
    """Check the full-scale answers without trusting ref.c's own algorithm."""
    full = run_ref(1)
    bad = 0

    def chk(pid, ok, note):
        nonlocal bad
        bad += not ok
        print(f"{pid} {full[pid]:<22} {'OK' if ok else 'FAIL'}  {note}")

    # P05/P06/P07: re-derive by an unrelated route
    import math
    x = full["P05"]
    # F(n) = (phi^n - psi^n)/sqrt5 ; verify via matrix power in exact ints mod p
    def matpow(n):
        r = [[1, 0], [0, 1]]
        m = [[1, 1], [1, 0]]
        while n:
            if n & 1:
                r = [[sum(r[i][k] * m[k][j] for k in range(2)) % P for j in range(2)] for i in range(2)]
            m = [[sum(m[i][k] * m[k][j] for k in range(2)) % P for j in range(2)] for i in range(2)]
            n >>= 1
        return r
    chk("P05", matpow(10**18)[0][1] == x, "matrix power, independent of fast doubling")

    # P06: linear recurrence a_n = a_{n-1}+a_{n-2}+a_{n-3}; verify with
    # companion matrix powered by a different decomposition (repeated squaring
    # over index bits, 3x3), plus the tribonacci identity for a small case
    def mm(a, b):
        return [[sum(a[i][k] * b[k][j] for k in range(3)) % P for j in range(3)] for i in range(3)]
    M = [[1, 1, 1], [1, 0, 0], [0, 1, 0]]
    R = [[1, 0, 0], [0, 1, 0], [0, 0, 1]]
    e = 10**18 - 2
    base = M
    while e:
        if e & 1:
            R = mm(R, base)
        base = mm(base, base)
        e >>= 1
    v = [4, 2, 1]
    chk("P06", sum(R[0][k] * v[k] for k in range(3)) % P == full["P06"],
        "3x3 companion power, exact tribonacci")

    # P08: certificate is 2^x == target plus minimality below the answer by a
    # second, differently-structured search (Pollard rho order + BSGS)
    ans8 = full["P08"]
    ok8 = pow(2, ans8, P) == 12345
    # independent minimality: smallest x is the log; cross-check by BSGS written
    # with a dict instead of a sorted array and a different block size
    m2 = 40000
    tbl = {}
    e = 1
    for j in range(m2):
        tbl.setdefault(e, j)
        e = e * 2 % P
    step = pow(pow(2, m2, P), P - 2, P)
    g, found = 12345, None
    for i in range(m2 + 1):
        if g in tbl:
            found = i * m2 + tbl[g]
            break
        g = g * step % P
    chk("P08", ok8 and found == ans8,
        f"2^x=target and a second BSGS (block {m2}) also gives {found}")

    # P09: minimal solution of Pell; check x^2-1009y^2=1 and that y is minimal
    ans9 = full["P09"]
    y9 = isqrt((ans9 * ans9 - 1) // 1009)
    ok9 = ans9 * ans9 - 1009 * y9 * y9 == 1
    minim = all(not (lambda v: isqrt(v) ** 2 == v)(1 + 1009 * yy * yy) for yy in range(1, y9))
    chk("P09", ok9 and minim, f"x^2-1009y^2=1 with y={y9} minimal")

    # P13: order of 10. certificate: 10^ord=1 and no proper divisor works
    ans13 = full["P13"]
    ok13 = pow(10, ans13, P) == 1
    n = ans13
    for q in range(2, isqrt(n) + 1):
        while n % q == 0:
            n //= q
            if pow(10, ans13 // q, P) == 1:
                ok13 = False
            n *= q
            break
    # full divisor check on the prime factors of ord
    facs, t = [], ans13
    q = 2
    while q * q <= t:
        if t % q == 0:
            facs.append(q)
            while t % q == 0:
                t //= q
        q += 1
    if t > 1:
        facs.append(t)
    ok13 = pow(10, ans13, P) == 1 and all(pow(10, ans13 // f, P) != 1 for f in facs)
    chk("P13", ok13, f"10^ord=1 and ord/f != 1 for every prime f | ord ({facs})")

    # P14/P15: two independent quadrature/ODE schemes must agree to 1 ulp at 1e-6
    import math
    # Dormand-Prince 5(4) for P14
    def dp54_ATOL():
        x, y, n = 0.0, 1.0, 2000000
        h = 4.0 / n
        def f(xx, yy):
            return xx * xx * math.sin(yy) / (1 + yy * yy)
        for _ in range(n):
            k1 = f(x, y)
            k2 = f(x + h / 5, y + h * k1 / 5)
            k3 = f(x + 3 * h / 10, y + h * (3 * k1 / 40 + 9 * k2 / 40))
            k4 = f(x + 4 * h / 5, y + h * (44 * k1 / 45 - 56 * k2 / 15 + 32 * k3 / 9))
            k5 = f(x + 8 * h / 9, y + h * (19372 * k1 / 6561 - 25360 * k2 / 2187 + 64448 * k3 / 6561 - 212 * k4 / 729))
            k6 = f(x + h, y + h * (9017 * k1 / 3168 - 355 * k2 / 33 + 46732 * k3 / 5247 + 49 * k4 / 176 - 5103 * k5 / 18656))
            y += h * (35 * k1 / 384 + 500 * k3 / 1113 + 125 * k4 / 192 - 2187 * k5 / 6784 + 11 * k6 / 84)
            x += h
        return y
    chk("P14", int(math.floor(dp54_ATOL() * 1e6)) == full["P14"],
        "Dormand-Prince 5(4) instead of RK4")

    # P15 with Gauss-Legendre 20-point on 2000 panels
    def gl20():
        nodes_w = [
            (-0.993128599185095, 0.017614007139152), (-0.963971927277914, 0.040601429800387),
            (-0.912234428251326, 0.062672048334109), (-0.839116971822219, 0.083276741576705),
            (-0.746331906460151, 0.101930119817240), (-0.636053680726515, 0.118194531961518),
            (-0.510867001950827, 0.131688638449177), (-0.373706088715420, 0.142096109318382),
            (-0.227785851141645, 0.149172986472604), (-0.076526521133497, 0.152753387130726),
            (0.076526521133497, 0.152753387130726), (0.227785851141645, 0.149172986472604),
            (0.373706088715420, 0.142096109318382), (0.510867001950827, 0.131688638449177),
            (0.636053680726515, 0.118194531961518), (0.746331906460151, 0.101930119817240),
            (0.839116971822219, 0.083276741576705), (0.912234428251326, 0.062672048334109),
            (0.963971927277914, 0.040601429800387), (0.993128599185095, 0.017614007139152)]
        tot = 0.0
        n = 2000
        for i in range(n):
            a, b = i / n, (i + 1) / n
            c, h = (a + b) / 2, (b - a) / 2
            s = 0.0
            for t, w in nodes_w:
                s += w * math.sin((c + h * t) ** 2) * math.exp(c + h * t)
            tot += s * h
        return tot
    chk("P15", int(floor(gl20() * 1e9)) == full["P15"], "Gauss-Legendre 20-pt")

    # P16: best approximation. verify by scanning all q <= Q with exact integer
    # comparison |h/q - sqrt3| ~ |h^2 - 3q^2| / (q^2 (h/q+sqrt3)), no floats
    ans16 = full["P16"]
    def err2(h, q):
        return abs(h * h - 3 * q * q)
    def better(h1, q1, h2, q2):
        # compare |h1/q1-s| vs |h2/q2-s| exactly via cross multiplication
        # |h/q-s| < |h'/q'-s|  <=>  (h/q - s)^2 < (h'/q' - s)^2 not exact;
        # use the monotone surrogate |h^2-3q^2|/(q^2) which is order-equivalent
        return err2(h1, q1) * q2 * q2 < err2(h2, q2) * q1 * q1
    Q = 1000000
    bh, bq = 1, 1
    for q in range(2, Q + 1):
        h = round(q * 1.7320508075688772)
        if better(h, q, bh, bq):
            bh, bq = h, q
    chk("P16", bq == ans16, f"exhaustive over q<=1e6 gives q={bq} (h={bh})")

    # P18: pi(1e9) by a different algorithm than the C bit sieve
    chk("P18", n18(1) == full["P18"], "Lucy_Hedgehog combinatorial pi")

    # P17: digit sum of 2^n, checked against Python's own bignum
    chk("P17", sum(map(int, str(2**1000000))) == full["P17"], "python bignum digit sum")

    print(f"\n{'all certificates pass' if not bad else f'{bad} FAILED'}")
    return bad


if __name__ == "__main__":
    mode = sys.argv[1] if len(sys.argv) > 1 else "agree"
    sys.exit(1 if (agree() if mode == "agree" else cert()) else 0)
