#!/usr/bin/env python3
"""Derive the Android signing key from a seed (the SHA_512_KEY secret).

    scripts/android_signing_key.py --seed-file FILE --out-dir DIR
    scripts/android_signing_key.py --seed TEXT --out-dir DIR

Writes DIR/hermit-signing.pk8 (PKCS#8 DER private key) and
DIR/hermit-signing.x509.pem (self-signed certificate), which is exactly what
`apksigner sign --key ... --cert ...` takes.

Everything is a pure function of the seed: the RSA-2048 key comes from a
SHA-256 counter-mode DRBG, the certificate has fixed fields (CN=Hermit,
validity 2026-01-01 .. 2049-12-31, serial from the modulus) and RSA PKCS#1
v1.5 signatures are deterministic. So the same secret yields the same
certificate on every machine and every CI run, and an installed APK can be
updated in place. No random source and no clock is read; only the standard
library is used.
"""
import argparse
import hashlib
import math
import os
import sys

E = 65537
KEY_BITS = 2048
PRIME_BITS = 1024

# First primes for trial division before the Miller-Rabin rounds.
SMALL_PRIMES = [p for p in range(3, 300) if all(p % d for d in range(2, int(p ** 0.5) + 1))]
MR_BASES = (2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47, 53, 59, 61, 67, 71)


class DRBG:
    """SHA-256 counter mode, seeded with SHA-256(tag || seed)."""

    def __init__(self, seed: bytes):
        self.key = hashlib.sha256(b"hermit-signing-key-v1\x00" + seed).digest()
        self.counter = 0
        self.buf = b""

    def read(self, n: int) -> bytes:
        while len(self.buf) < n:
            c = self.counter.to_bytes(8, "little")
            self.counter += 1
            self.buf += hashlib.sha256(self.key + c).digest()
        out, self.buf = self.buf[:n], self.buf[n:]
        return out


def is_probable_prime(n: int) -> bool:
    d = n - 1
    s = 0
    while d % 2 == 0:
        d //= 2
        s += 1
    for a in MR_BASES:
        if a >= n:
            continue
        x = pow(a, d, n)
        if x == 1 or x == n - 1:
            continue
        for _ in range(s - 1):
            x = (x * x) % n
            if x == n - 1:
                break
        else:
            return False
    return True


def gen_prime(rng: DRBG, avoid: int | None = None) -> int:
    while True:
        cand = int.from_bytes(rng.read(PRIME_BITS // 8), "big")
        # Top two bits set so p*q is a full 2048 bits; odd so it can be prime.
        cand |= (1 << (PRIME_BITS - 1)) | (1 << (PRIME_BITS - 2)) | 1
        if cand == avoid:
            continue
        if any(cand % p == 0 for p in SMALL_PRIMES):
            continue
        if math.gcd(E, cand - 1) != 1:
            continue
        if is_probable_prime(cand):
            return cand


def gen_key(seed: bytes):
    rng = DRBG(seed)
    while True:
        p = gen_prime(rng)
        q = gen_prime(rng, avoid=p)
        if p == q:
            continue
        if p < q:
            p, q = q, p  # keep q < p; not required, but stable across runs
        n = p * q
        if n.bit_length() != KEY_BITS:
            continue
        phi = (p - 1) * (q - 1)
        d = pow(E, -1, phi)
        return dict(n=n, e=E, d=d, p=p, q=q,
                    dp=d % (p - 1), dq=d % (q - 1),
                    qinv=pow(q, -1, p))


# ── DER ────────────────────────────────────────────────────────────────

def der_len(n: int) -> bytes:
    if n < 0x80:
        return bytes([n])
    b = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(b)]) + b


def tlv(tag: int, content: bytes) -> bytes:
    return bytes([tag]) + der_len(len(content)) + content


def der_int(v: int) -> bytes:
    if v == 0:
        return tlv(0x02, b"\x00")
    b = v.to_bytes((v.bit_length() + 7) // 8, "big")
    if b[0] & 0x80:
        b = b"\x00" + b
    return tlv(0x02, b)


def der_seq(*parts: bytes) -> bytes:
    return tlv(0x30, b"".join(parts))


OID_RSA_ENCRYPTION = bytes.fromhex("2a864886f70d010101")
OID_SHA256_WITH_RSA = bytes.fromhex("2a864886f70d01010b")
OID_SHA256 = bytes.fromhex("608648016503040201")
OID_CN = bytes.fromhex("550403")
OID_O = bytes.fromhex("55040a")


def der_oid(oid: bytes) -> bytes:
    return tlv(0x06, oid)


def der_alg(oid: bytes) -> bytes:
    return der_seq(der_oid(oid), tlv(0x05, b""))


def rsa_pkcs1_private(k) -> bytes:
    return der_seq(der_int(0), der_int(k["n"]), der_int(k["e"]), der_int(k["d"]),
                   der_int(k["p"]), der_int(k["q"]), der_int(k["dp"]),
                   der_int(k["dq"]), der_int(k["qinv"]))


def pkcs8_private(k) -> bytes:
    return der_seq(der_int(0), der_alg(OID_RSA_ENCRYPTION),
                   tlv(0x04, rsa_pkcs1_private(k)))


def spki(k) -> bytes:
    pub = der_seq(der_int(k["n"]), der_int(k["e"]))
    bits = tlv(0x03, b"\x00" + pub)
    return der_seq(der_alg(OID_RSA_ENCRYPTION), bits)


def rdn(oid: bytes, value: str) -> bytes:
    return tlv(0x31, der_seq(der_oid(oid), tlv(0x0c, value.encode("utf-8"))))


def sign_sha256(k, msg: bytes) -> bytes:
    digest = hashlib.sha256(msg).digest()
    digest_info = der_seq(der_alg(OID_SHA256), tlv(0x04, digest))
    size = KEY_BITS // 8
    pad = size - len(digest_info) - 3
    em = b"\x00\x01" + b"\xff" * pad + b"\x00" + digest_info
    sig = pow(int.from_bytes(em, "big"), k["d"], k["n"])
    return sig.to_bytes(size, "big")


def make_cert(k) -> bytes:
    # Serial: derived from the modulus so it is stable and non-zero.
    h = hashlib.sha256(k["n"].to_bytes(KEY_BITS // 8, "big")).digest()
    serial = bytes([h[0] & 0x7f]) + h[1:8]
    if not any(serial):
        serial = b"\x00\x00\x00\x00\x00\x00\x00\x01"

    name = der_seq(rdn(OID_CN, "Hermit"), rdn(OID_O, "WHC2006"))
    # UTCTime: 2026-01-01 .. 2049-12-31 (fixed, so the certificate is
    # reproducible and still valid long after the release).
    validity = der_seq(tlv(0x17, b"260101000000Z"), tlv(0x17, b"491231235959Z"))

    tbs = der_seq(
        tlv(0xa0, b"\x02\x01\x02"),          # version v3
        der_int(int.from_bytes(serial, "big")),
        der_alg(OID_SHA256_WITH_RSA),
        name,
        validity,
        name,
        spki(k),
    )
    sig = sign_sha256(k, tbs)
    return der_seq(tbs, der_alg(OID_SHA256_WITH_RSA), tlv(0x03, b"\x00" + sig))


def pem_cert(der: bytes) -> str:
    import base64
    b = base64.b64encode(der).decode("ascii")
    lines = [b[i:i + 64] for i in range(0, len(b), 64)]
    return "-----BEGIN CERTIFICATE-----\n" + "\n".join(lines) + "\n-----END CERTIFICATE-----\n"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--seed", help="seed text (the secret itself)")
    g.add_argument("--seed-file", help="file holding the seed; '-' reads stdin")
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--name", default="hermit-signing",
                    help="output basename (default hermit-signing)")
    args = ap.parse_args()

    if args.seed is not None:
        seed = args.seed.encode("utf-8")
    elif args.seed_file == "-":
        seed = sys.stdin.buffer.read().rstrip(b"\r\n")
    else:
        with open(args.seed_file, "rb") as f:
            seed = f.read().rstrip(b"\r\n")
    if not seed:
        print("empty seed", file=sys.stderr)
        return 1

    k = gen_key(seed)
    cert = make_cert(k)

    os.makedirs(args.out_dir, exist_ok=True)
    key_path = os.path.join(args.out_dir, args.name + ".pk8")
    cert_path = os.path.join(args.out_dir, args.name + ".x509.pem")
    with open(key_path, "wb") as f:
        f.write(pkcs8_private(k))
    os.chmod(key_path, 0o600)
    with open(cert_path, "w", encoding="ascii") as f:
        f.write(pem_cert(cert))
    print("cert sha256: " + hashlib.sha256(cert).hexdigest())
    print(key_path)
    print(cert_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
