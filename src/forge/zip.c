/* Deterministic ZIP + hashing for the forge.
 *
 * The archive this writes is byte-identical for identical inputs: no mtime,
 * no extra fields, a fixed creation version and the entries in the order the
 * caller asked for. That property is what lets the store name an APK by its
 * own hash and still find it next time.
 */

#include "cst_forge.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── buffer ─────────────────────────────────────────────────────────── */

void cst_fbuf_init(cst_fbuf_t *b) {
  if (b) memset(b, 0, sizeof(*b));
}

void cst_fbuf_free(cst_fbuf_t *b) {
  if (!b) return;
  free(b->p);
  memset(b, 0, sizeof(*b));
}

int cst_fbuf_reserve(cst_fbuf_t *b, size_t extra) {
  if (!b) return -1;
  if (b->len + extra <= b->cap) return 0;
  size_t want = b->cap ? b->cap : 4096;
  while (want < b->len + extra) {
    if (want > (size_t)1 << 30) return -1;
    want *= 2;
  }
  unsigned char *p = realloc(b->p, want);
  if (!p) return -1;
  b->p = p;
  b->cap = want;
  return 0;
}

int cst_fbuf_put(cst_fbuf_t *b, const void *data, size_t n) {
  if (!b) return -1;
  if (n == 0) return 0;
  if (cst_fbuf_reserve(b, n) != 0) return -1;
  if (data) memcpy(b->p + b->len, data, n);
  else memset(b->p + b->len, 0, n);
  b->len += n;
  return 0;
}

int cst_fbuf_puts(cst_fbuf_t *b, const char *s) {
  return s ? cst_fbuf_put(b, s, strlen(s)) : 0;
}

int cst_fbuf_printf(cst_fbuf_t *b, const char *fmt, ...) {
  if (!b || !fmt) return -1;
  va_list ap;
  va_start(ap, fmt);
  va_list cp;
  va_copy(cp, ap);
  int n = vsnprintf(NULL, 0, fmt, cp);
  va_end(cp);
  if (n < 0) {
    va_end(ap);
    return -1;
  }
  if (cst_fbuf_reserve(b, (size_t)n + 1) != 0) {
    va_end(ap);
    return -1;
  }
  vsnprintf((char *)b->p + b->len, (size_t)n + 1, fmt, ap);
  va_end(ap);
  b->len += (size_t)n;
  return 0;
}

int cst_fbuf_u8(cst_fbuf_t *b, unsigned v) {
  unsigned char c = (unsigned char)(v & 0xff);
  return cst_fbuf_put(b, &c, 1);
}

int cst_fbuf_u16le(cst_fbuf_t *b, unsigned v) {
  unsigned char c[2] = {(unsigned char)(v & 0xff), (unsigned char)((v >> 8) & 0xff)};
  return cst_fbuf_put(b, c, 2);
}

int cst_fbuf_u32le(cst_fbuf_t *b, uint32_t v) {
  unsigned char c[4] = {(unsigned char)(v & 0xff), (unsigned char)((v >> 8) & 0xff),
                        (unsigned char)((v >> 16) & 0xff),
                        (unsigned char)((v >> 24) & 0xff)};
  return cst_fbuf_put(b, c, 4);
}

int cst_fbuf_u64le(cst_fbuf_t *b, uint64_t v) {
  unsigned char c[8];
  for (int i = 0; i < 8; i++) c[i] = (unsigned char)((v >> (8 * i)) & 0xff);
  return cst_fbuf_put(b, c, 8);
}

int cst_fbuf_patch_u32le(cst_fbuf_t *b, size_t at, uint32_t v) {
  if (!b || at + 4 > b->len) return -1;
  for (int i = 0; i < 4; i++) b->p[at + i] = (unsigned char)((v >> (8 * i)) & 0xff);
  return 0;
}

int cst_fbuf_patch_u64le(cst_fbuf_t *b, size_t at, uint64_t v) {
  if (!b || at + 8 > b->len) return -1;
  for (int i = 0; i < 8; i++) b->p[at + i] = (unsigned char)((v >> (8 * i)) & 0xff);
  return 0;
}

unsigned char *cst_fbuf_steal(cst_fbuf_t *b, size_t *len_out) {
  if (!b) return NULL;
  unsigned char *p = b->p;
  if (len_out) *len_out = b->len;
  memset(b, 0, sizeof(*b));
  return p;
}

/* ── SHA-256 ────────────────────────────────────────────────────────── */

static const uint32_t SHA256_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const unsigned char *p) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++)
    w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
           ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
  uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t s1 = ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = hh + s1 + ch + SHA256_K[i] + w[i];
    uint32_t s0 = ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = s0 + maj;
    hh = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  h[0] += a;
  h[1] += b;
  h[2] += c;
  h[3] += d;
  h[4] += e;
  h[5] += f;
  h[6] += g;
  h[7] += hh;
}

void cst_forge_sha256_init(cst_forge_sha256_ctx *c) {
  if (!c) return;
  c->h[0] = 0x6a09e667;
  c->h[1] = 0xbb67ae85;
  c->h[2] = 0x3c6ef372;
  c->h[3] = 0xa54ff53a;
  c->h[4] = 0x510e527f;
  c->h[5] = 0x9b05688c;
  c->h[6] = 0x1f83d9ab;
  c->h[7] = 0x5be0cd19;
  c->bits = 0;
  c->n = 0;
}

void cst_forge_sha256_update(cst_forge_sha256_ctx *c, const void *data, size_t n) {
  if (!c || (!data && n)) return;
  const unsigned char *p = data;
  c->bits += (uint64_t)n * 8;
  if (c->n) {
    size_t take = 64 - c->n;
    if (take > n) take = n;
    memcpy(c->buf + c->n, p, take);
    c->n += take;
    p += take;
    n -= take;
    if (c->n == 64) {
      sha256_block(c->h, c->buf);
      c->n = 0;
    }
  }
  while (n >= 64) {
    sha256_block(c->h, p);
    p += 64;
    n -= 64;
  }
  if (n) {
    memcpy(c->buf, p, n);
    c->n = n;
  }
}

void cst_forge_sha256_final(cst_forge_sha256_ctx *c, unsigned char out[32]) {
  if (!c || !out) return;
  uint64_t bits = c->bits;
  unsigned char pad[72];
  size_t padn = (c->n < 56) ? 56 - c->n : 120 - c->n;
  memset(pad, 0, sizeof(pad));
  pad[0] = 0x80;
  for (int i = 0; i < 8; i++) pad[padn + i] = (unsigned char)((bits >> (56 - 8 * i)) & 0xff);
  cst_forge_sha256_update(c, pad, padn + 8);
  for (int i = 0; i < 8; i++) {
    out[i * 4] = (unsigned char)(c->h[i] >> 24);
    out[i * 4 + 1] = (unsigned char)(c->h[i] >> 16);
    out[i * 4 + 2] = (unsigned char)(c->h[i] >> 8);
    out[i * 4 + 3] = (unsigned char)(c->h[i]);
  }
}

void cst_forge_sha256(const void *data, size_t n, unsigned char out[32]) {
  cst_forge_sha256_ctx c;
  cst_forge_sha256_init(&c);
  cst_forge_sha256_update(&c, data, n);
  cst_forge_sha256_final(&c, out);
}

void cst_forge_sha256_hex(const void *data, size_t n, char out[65]) {
  unsigned char d[32];
  static const char hexd[] = "0123456789abcdef";
  cst_forge_sha256(data, n, d);
  for (int i = 0; i < 32; i++) {
    out[i * 2] = hexd[d[i] >> 4];
    out[i * 2 + 1] = hexd[d[i] & 0xf];
  }
  out[64] = 0;
}

/* ── CRC-32 / Adler-32 ──────────────────────────────────────────────── */

static uint32_t g_crc_tab[256];
static int g_crc_ready;

static void crc_init(void) {
  if (g_crc_ready) return;
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int k = 0; k < 8; k++) c = (c & 1) ? 0xedb88320u ^ (c >> 1) : (c >> 1);
    g_crc_tab[i] = c;
  }
  g_crc_ready = 1;
}

uint32_t cst_forge_crc32(uint32_t crc, const void *data, size_t n) {
  crc_init();
  const unsigned char *p = data;
  uint32_t c = crc ^ 0xffffffffu;
  for (size_t i = 0; i < n; i++) c = g_crc_tab[(c ^ p[i]) & 0xff] ^ (c >> 8);
  return c ^ 0xffffffffu;
}

uint32_t cst_forge_adler32(uint32_t adler, const void *data, size_t n) {
  const unsigned char *p = data;
  uint32_t a = adler & 0xffff, b = (adler >> 16) & 0xffff;
  if (!adler) a = 1;
  while (n) {
    size_t chunk = n > 5552 ? 5552 : n;
    n -= chunk;
    while (chunk--) {
      a += *p++;
      b += a;
    }
    a %= 65521;
    b %= 65521;
  }
  return (b << 16) | a;
}

/* ── deflate: stored blocks only ────────────────────────────────────── */

/* A stored deflate stream is legal, needs no Huffman tables and costs only 5
 * bytes per 64 KiB. For the shells and assets the forge writes, the ratio is
 * not worth a compressor in the binary; the outer ZIP writer decides per entry
 * and stores when the deflated form would be larger anyway. */
static int deflate_stored(cst_fbuf_t *out, const unsigned char *data, size_t n) {
  size_t off = 0;
  if (n == 0) {
    /* An empty deflate stream is one final stored block of length 0. */
    cst_fbuf_u8(out, 1);
    cst_fbuf_u16le(out, 0);
    cst_fbuf_u16le(out, 0xffff);
    return 0;
  }
  while (off < n) {
    size_t chunk = n - off;
    if (chunk > 65535) chunk = 65535;
    int last = (off + chunk == n);
    if (cst_fbuf_u8(out, last ? 1 : 0) != 0) return -1;
    if (cst_fbuf_u16le(out, (unsigned)chunk) != 0) return -1;
    if (cst_fbuf_u16le(out, (unsigned)(~chunk & 0xffff)) != 0) return -1;
    if (cst_fbuf_put(out, data + off, chunk) != 0) return -1;
    off += chunk;
  }
  return 0;
}

/* ── inflate (RFC 1951) ────────────────────────────────────────────── */

/* Reading a shell built by aapt2 needs a real decoder: the manifest and the
 * resources come out deflated with dynamic Huffman tables, so "stored blocks
 * only" would fail on the first entry the forge has to patch. */

typedef struct {
  const unsigned char *in;
  size_t n;
  size_t at;
  uint32_t bitbuf;
  int bitcnt;
  int bad; /* set once the stream is malformed */
} bitstr_t;

static unsigned bits_get(bitstr_t *b, int need) {
  while (b->bitcnt < need) {
    if (b->at >= b->n) {
      b->bad = 1;
      return 0;
    }
    b->bitbuf |= (uint32_t)b->in[b->at++] << b->bitcnt;
    b->bitcnt += 8;
  }
  unsigned v = b->bitbuf & ((1u << need) - 1);
  b->bitbuf >>= need;
  b->bitcnt -= need;
  return v;
}

/** Canonical Huffman decoding table: counts per length plus sorted symbols. */
typedef struct {
  unsigned short count[16];
  unsigned short sym[288];
} huff_t;

static int huff_build(huff_t *h, const unsigned char *lens, int n) {
  memset(h->count, 0, sizeof(h->count));
  for (int i = 0; i < n; i++) h->count[lens[i]]++;
  if (h->count[0] == n) return 0; /* no codes at all: legal */
  int left = 1;
  for (int len = 1; len < 16; len++) {
    left <<= 1;
    left -= h->count[len];
    if (left < 0) return -1; /* over-subscribed */
  }
  unsigned short offs[16];
  offs[1] = 0;
  for (int len = 1; len < 15; len++) offs[len + 1] = (unsigned short)(offs[len] + h->count[len]);
  for (int i = 0; i < n; i++)
    if (lens[i]) h->sym[offs[lens[i]]++] = (unsigned short)i;
  return left; /* 0 = complete, >0 = incomplete */
}

static int huff_decode(bitstr_t *b, const huff_t *h) {
  int code = 0, first = 0, index = 0;
  for (int len = 1; len < 16; len++) {
    code |= (int)bits_get(b, 1);
    if (b->bad) return -1;
    int count = h->count[len];
    if (code - count < first) return h->sym[index + (code - first)];
    index += count;
    first += count;
    first <<= 1;
    code <<= 1;
  }
  return -1;
}

static const unsigned short LEN_BASE[29] = {
    3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const unsigned char LEN_EXTRA[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
                                            1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                            4, 4, 4, 4, 5, 5, 5, 5, 0};
static const unsigned short DIST_BASE[30] = {
    1,    2,    3,    4,    5,    7,     9,     13,    17,   25,
    33,   49,   65,   97,   129,  193,   257,   385,   513,  769,
    1025, 1537, 2049, 3073, 4097, 6145,  8193,  12289, 16385, 24577};
static const unsigned char DIST_EXTRA[30] = {0, 0, 0,  0,  1,  1,  2,  2,
                                             3, 3, 4,  4,  5,  5,  6,  6,
                                             7, 7, 8,  8,  9,  9,  10, 10,
                                             11, 11, 12, 12, 13, 13};

static int inflate_codes(bitstr_t *b, cst_fbuf_t *out, const huff_t *lit,
                         const huff_t *dist) {
  for (;;) {
    int sym = huff_decode(b, lit);
    if (sym < 0) return -1;
    if (sym < 256) {
      if (cst_fbuf_u8(out, (unsigned)sym) != 0) return -1;
      continue;
    }
    if (sym == 256) return 0;
    sym -= 257;
    if (sym >= 29) return -1;
    size_t len = LEN_BASE[sym] + bits_get(b, LEN_EXTRA[sym]);
    int dsym = huff_decode(b, dist);
    if (dsym < 0 || dsym >= 30) return -1;
    size_t d = DIST_BASE[dsym] + bits_get(b, DIST_EXTRA[dsym]);
    if (b->bad || d > out->len) return -1;
    /* Overlapping copies are how RLE works, so go byte by byte. */
    size_t from = out->len - d;
    if (cst_fbuf_reserve(out, len) != 0) return -1;
    for (size_t i = 0; i < len; i++) out->p[out->len + i] = out->p[from + i];
    out->len += len;
  }
}

static int inflate_stored(bitstr_t *b, cst_fbuf_t *out) {
  b->bitbuf = 0;
  b->bitcnt = 0;
  if (b->at + 4 > b->n) return -1;
  unsigned len = (unsigned)b->in[b->at] | ((unsigned)b->in[b->at + 1] << 8);
  unsigned nlen = (unsigned)b->in[b->at + 2] | ((unsigned)b->in[b->at + 3] << 8);
  b->at += 4;
  if ((len ^ 0xffffu) != nlen) return -1;
  if (b->at + len > b->n) return -1;
  if (cst_fbuf_put(out, b->in + b->at, len) != 0) return -1;
  b->at += len;
  return 0;
}

static int inflate_fixed(bitstr_t *b, cst_fbuf_t *out) {
  static huff_t lit, dist;
  static int ready;
  if (!ready) {
    unsigned char lens[288];
    for (int i = 0; i < 144; i++) lens[i] = 8;
    for (int i = 144; i < 256; i++) lens[i] = 9;
    for (int i = 256; i < 280; i++) lens[i] = 7;
    for (int i = 280; i < 288; i++) lens[i] = 8;
    /* An incomplete table is legal (the fixed distance tree is one), so only
     * an over-subscribed table is an error. */
    if (huff_build(&lit, lens, 288) < 0) return -1;
    for (int i = 0; i < 30; i++) lens[i] = 5;
    if (huff_build(&dist, lens, 30) < 0) return -1;
    ready = 1;
  }
  return inflate_codes(b, out, &lit, &dist);
}

static int inflate_dynamic(bitstr_t *b, cst_fbuf_t *out) {
  static const unsigned char ORDER[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                         11, 4,  12, 3, 13, 2, 14, 1, 15};
  unsigned nlen = bits_get(b, 5) + 257;
  unsigned ndist = bits_get(b, 5) + 1;
  unsigned ncode = bits_get(b, 4) + 4;
  if (b->bad || nlen > 286 || ndist > 30) return -1;

  unsigned char lens[320];
  memset(lens, 0, sizeof(lens));
  for (unsigned i = 0; i < ncode; i++) lens[ORDER[i]] = (unsigned char)bits_get(b, 3);
  huff_t codes;
  if (huff_build(&codes, lens, 19) < 0) return -1;

  unsigned idx = 0;
  while (idx < nlen + ndist) {
    int sym = huff_decode(b, &codes);
    if (sym < 0) return -1;
    if (sym < 16) {
      lens[idx++] = (unsigned char)sym;
      continue;
    }
    unsigned char val = 0;
    unsigned rep;
    if (sym == 16) {
      if (idx == 0) return -1;
      val = lens[idx - 1];
      rep = 3 + bits_get(b, 2);
    } else if (sym == 17) {
      rep = 3 + bits_get(b, 3);
    } else {
      rep = 11 + bits_get(b, 7);
    }
    if (b->bad || idx + rep > nlen + ndist) return -1;
    while (rep--) lens[idx++] = val;
  }

  huff_t lit, dist;
  int rc = huff_build(&lit, lens, (int)nlen);
  if (rc < 0) return -1;
  rc = huff_build(&dist, lens + nlen, (int)ndist);
  if (rc < 0) return -1;
  return inflate_codes(b, out, &lit, &dist);
}

static int inflate_any(const unsigned char *in, size_t n, cst_fbuf_t *out,
                       char *err, size_t err_sz) {
  bitstr_t b;
  memset(&b, 0, sizeof(b));
  b.in = in;
  b.n = n;
  int final = 0;
  while (!final) {
    final = (int)bits_get(&b, 1);
    unsigned type = bits_get(&b, 2);
    if (b.bad) {
      snprintf(err, err_sz, "deflate stream truncated");
      return -1;
    }
    int rc;
    if (type == 0) rc = inflate_stored(&b, out);
    else if (type == 1) rc = inflate_fixed(&b, out);
    else if (type == 2) rc = inflate_dynamic(&b, out);
    else {
      snprintf(err, err_sz, "deflate block type 3 is reserved");
      return -1;
    }
    if (rc != 0) {
      snprintf(err, err_sz, "malformed deflate data");
      return -1;
    }
  }
  return 0;
}

/* ── ZIP: read ──────────────────────────────────────────────────────── */

static uint32_t rd32(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static unsigned rd16(const unsigned char *p) {
  return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

int cst_forge_zip_open(cst_zip_t *z, const void *data, size_t n) {
  if (!z) return -1;
  memset(z, 0, sizeof(*z));
  if (!data || n < 22) return -1;
  const unsigned char *p = data;

  /* End of central directory: scan backwards for its signature. */
  size_t eocd = 0;
  int found = 0;
  for (size_t i = n - 22 + 1; i-- > 0;) {
    if (rd32(p + i) == 0x06054b50u) {
      eocd = i;
      found = 1;
      break;
    }
    if (n - i > 65557) break;
  }
  if (!found) return -1;

  unsigned count = rd16(p + eocd + 10);
  uint32_t cd_off = rd32(p + eocd + 16);
  if (cd_off >= n) return -1;
  if (count == 0) {
    z->data = malloc(n);
    if (!z->data) return -1;
    memcpy(z->data, data, n);
    z->len = n;
    z->cd_off = cd_off;
    return 0;
  }
  if (count > 4096) return -1;

  cst_zip_ent_t *ents = calloc(count, sizeof(*ents));
  if (!ents) return -1;

  size_t at = cd_off;
  for (unsigned i = 0; i < count; i++) {
    if (at + 46 > n || rd32(p + at) != 0x02014b50u) {
      free(ents);
      return -1;
    }
    unsigned nlen = rd16(p + at + 28);
    unsigned xlen = rd16(p + at + 30);
    unsigned clen = rd16(p + at + 32);
    if (at + 46 + nlen + xlen + clen > n) {
      free(ents);
      return -1;
    }
    size_t name_n = nlen < sizeof(ents[i].name) - 1 ? nlen : sizeof(ents[i].name) - 1;
    memcpy(ents[i].name, p + at + 46, name_n);
    ents[i].name[name_n] = 0;
    ents[i].method = (uint16_t)rd16(p + at + 10);
    ents[i].crc = rd32(p + at + 16);
    ents[i].packed = rd32(p + at + 20);
    ents[i].size = rd32(p + at + 24);
    ents[i].hdr_off = rd32(p + at + 42);

    size_t lh = ents[i].hdr_off;
    if (lh + 30 > n || rd32(p + lh) != 0x04034b50u) {
      free(ents);
      return -1;
    }
    unsigned lnlen = rd16(p + lh + 26);
    unsigned lxlen = rd16(p + lh + 28);
    ents[i].data_off = (uint32_t)(lh + 30 + lnlen + lxlen);
    if ((size_t)ents[i].data_off + ents[i].packed > n) {
      free(ents);
      return -1;
    }
    at += 46 + nlen + xlen + clen;
  }

  z->data = malloc(n);
  if (!z->data) {
    free(ents);
    return -1;
  }
  memcpy(z->data, data, n);
  z->len = n;
  z->ent = ents;
  z->n = (int)count;
  z->cd_off = cd_off;
  return 0;
}

void cst_forge_zip_close(cst_zip_t *z) {
  if (!z) return;
  free(z->ent);
  free(z->data);
  memset(z, 0, sizeof(*z));
}

const cst_zip_ent_t *cst_forge_zip_find(const cst_zip_t *z, const char *name) {
  if (!z || !name) return NULL;
  for (int i = 0; i < z->n; i++)
    if (strcmp(z->ent[i].name, name) == 0) return &z->ent[i];
  return NULL;
}

const unsigned char *cst_forge_zip_data(const cst_zip_t *z, const cst_zip_ent_t *e) {
  if (!z || !e || !z->data) return NULL;
  if ((size_t)e->data_off + e->packed > z->len) return NULL;
  return z->data + e->data_off;
}

/** The entry's payload, inflated when needed. `out` is reset and filled. */
int cst_forge_zip_read(const cst_zip_t *z, const cst_zip_ent_t *e, cst_fbuf_t *out,
                       char *err, size_t err_sz) {
  if (!z || !e || !out) return -1;
  cst_fbuf_init(out);
  const unsigned char *d = cst_forge_zip_data(z, e);
  if (!d) {
    if (err) snprintf(err, err_sz, "entry %s is out of bounds", e->name);
    return -1;
  }
  if (e->method == 0) {
    if (cst_fbuf_put(out, d, e->packed) != 0) {
      if (err) snprintf(err, err_sz, "out of memory");
      return -1;
    }
    return 0;
  }
  if (e->method == 8)
    return inflate_any(d, e->packed, out, err, err_sz);
  if (err) snprintf(err, err_sz, "entry %s uses method %u", e->name, e->method);
  return -1;
}

/* ── ZIP: write ─────────────────────────────────────────────────────── */

/* DOS date/time for 1980-01-01 00:00:00 — the zip epoch. Fixed on purpose:
 * a forged archive must hash the same every time it is rebuilt. */
#define DOS_DATE 0x0021u
#define DOS_TIME 0x0000u

/* 4-byte alignment for every payload, the way zipalign does it: Android maps
 * an uncompressed resources.arsc and the native libraries in place, and both
 * have to start on a boundary. The padding rides in a local-header extra
 * field, so the archive stays a plain zip. */
#define ZIP_ALIGN 4
#define ZIP_PAD_ID 0xd935u /* what zipalign uses for its padding field */

/** The extra-field length that lands `data_off` on an alignment boundary.
 *  Returns 0 when no field is needed (a field is at least 4 bytes). */
static size_t zip_pad_len(size_t data_off) {
  size_t pad = (ZIP_ALIGN - (data_off % ZIP_ALIGN)) % ZIP_ALIGN;
  return pad ? pad + ZIP_ALIGN : 0;
}

static int zip_local(cst_fbuf_t *out, const cst_zip_new_ent_t *e,
                     const unsigned char *packed, size_t packed_n, uint32_t crc,
                     size_t *data_off, size_t extra_len) {
  size_t name_n = strlen(e->name);
  if (cst_fbuf_u32le(out, 0x04034b50u) != 0) return -1;
  cst_fbuf_u16le(out, 20);                 /* version needed */
  cst_fbuf_u16le(out, 0);                  /* flags: no descriptor, no utf8 */
  cst_fbuf_u16le(out, e->deflate ? 8 : 0); /* method */
  cst_fbuf_u16le(out, DOS_TIME);
  cst_fbuf_u16le(out, DOS_DATE);
  cst_fbuf_u32le(out, crc);
  cst_fbuf_u32le(out, (uint32_t)packed_n);
  cst_fbuf_u32le(out, (uint32_t)e->len);
  cst_fbuf_u16le(out, (unsigned)name_n);
  cst_fbuf_u16le(out, (unsigned)extra_len);
  if (cst_fbuf_put(out, e->name, name_n) != 0) return -1;
  if (extra_len) {
    cst_fbuf_u16le(out, ZIP_PAD_ID);
    cst_fbuf_u16le(out, (unsigned)(extra_len - 4));
    for (size_t i = 0; i < extra_len - 4; i++)
      if (cst_fbuf_u8(out, 0) != 0) return -1;
  }
  *data_off = out->len;
  return cst_fbuf_put(out, packed, packed_n);
}

/** Pack one entry: deflate on request, but stored when that is not smaller. */
static int zip_pack(const cst_zip_new_ent_t *e, cst_fbuf_t *packed, int *deflated,
                    char *err, size_t err_sz) {
  *deflated = 0;
  cst_fbuf_init(packed);
  if (!e->deflate || e->len == 0) {
    if (cst_fbuf_put(packed, e->data, e->len) != 0) {
      snprintf(err, err_sz, "out of memory");
      return -1;
    }
    return 0;
  }
  cst_fbuf_t z;
  cst_fbuf_init(&z);
  if (deflate_stored(&z, e->data, e->len) != 0) {
    cst_fbuf_free(&z);
    snprintf(err, err_sz, "deflate failed");
    return -1;
  }
  if (z.len < e->len) {
    *packed = z;
    *deflated = 1;
  } else {
    cst_fbuf_free(&z);
    if (cst_fbuf_put(packed, e->data, e->len) != 0) {
      snprintf(err, err_sz, "out of memory");
      return -1;
    }
  }
  return 0;
}

int cst_forge_zip_write(cst_fbuf_t *out, const cst_zip_new_ent_t *ents, int n,
                        char *err, size_t err_sz) {
  if (!out || (n && !ents)) return -1;
  char dummy[1];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  (void)err_sz;
  err[0] = 0;

  /* Each entry's local header offset, filled as the body is written. */
  uint32_t *off = calloc((size_t)(n > 0 ? n : 1), sizeof(*off));
  uint32_t *packed_n = calloc((size_t)(n > 0 ? n : 1), sizeof(*packed_n));
  uint32_t *crcs = calloc((size_t)(n > 0 ? n : 1), sizeof(*crcs));
  unsigned char *methods = calloc((size_t)(n > 0 ? n : 1), 1);
  uint16_t *extras = calloc((size_t)(n > 0 ? n : 1), sizeof(*extras));
  if (!off || !packed_n || !crcs || !methods || !extras) {
    free(off); free(packed_n); free(crcs); free(methods); free(extras);
    snprintf(err, err_sz, "out of memory");
    return -1;
  }

  for (int i = 0; i < n; i++) {
    cst_fbuf_t packed;
    int deflated = 0;
    if (zip_pack(&ents[i], &packed, &deflated, err, err_sz) != 0) {
      cst_fbuf_free(&packed);
      free(off); free(packed_n); free(crcs); free(methods); free(extras);
      return -1;
    }
    crcs[i] = cst_forge_crc32(0, ents[i].data, ents[i].len);
    packed_n[i] = (uint32_t)packed.len;
    methods[i] = (unsigned char)(deflated ? 8 : 0);
    off[i] = (uint32_t)out->len;
    cst_zip_new_ent_t e = ents[i];
    e.deflate = deflated;
    /* Where the payload would start with no extra field, then how much
     * padding makes it aligned. */
    size_t bare = out->len + 30 + strlen(e.name);
    extras[i] = (uint16_t)zip_pad_len(bare);
    size_t data_off = 0;
    int rc = zip_local(out, &e, packed.p, packed.len, crcs[i], &data_off,
                       extras[i]);
    cst_fbuf_free(&packed);
    if (rc != 0) {
      free(off); free(packed_n); free(crcs); free(methods); free(extras);
      snprintf(err, err_sz, "out of memory");
      return -1;
    }
  }

  size_t cd_start = out->len;
  for (int i = 0; i < n; i++) {
    size_t name_n = strlen(ents[i].name);
    if (cst_fbuf_u32le(out, 0x02014b50u) != 0) goto oom;
    cst_fbuf_u16le(out, 20);   /* version made by */
    cst_fbuf_u16le(out, 20);   /* version needed */
    cst_fbuf_u16le(out, 0);    /* flags */
    cst_fbuf_u16le(out, methods[i]);
    cst_fbuf_u16le(out, DOS_TIME);
    cst_fbuf_u16le(out, DOS_DATE);
    cst_fbuf_u32le(out, crcs[i]);
    cst_fbuf_u32le(out, packed_n[i]);
    cst_fbuf_u32le(out, (uint32_t)ents[i].len);
    cst_fbuf_u16le(out, (unsigned)name_n);
    cst_fbuf_u16le(out, extras[i]); /* must match the local header */
    cst_fbuf_u16le(out, 0);    /* comment */
    cst_fbuf_u16le(out, 0);    /* disk start */
    cst_fbuf_u16le(out, 0);    /* internal attrs */
    cst_fbuf_u32le(out, 0);    /* external attrs */
    cst_fbuf_u32le(out, off[i]);
    if (cst_fbuf_put(out, ents[i].name, name_n) != 0) goto oom;
    if (extras[i]) {
      cst_fbuf_u16le(out, ZIP_PAD_ID);
      cst_fbuf_u16le(out, (unsigned)(extras[i] - 4));
      for (size_t k = 0; k < (size_t)extras[i] - 4; k++)
        if (cst_fbuf_u8(out, 0) != 0) goto oom;
    }
  }
  size_t cd_len = out->len - cd_start;

  if (cst_fbuf_u32le(out, 0x06054b50u) != 0) goto oom;
  cst_fbuf_u16le(out, 0);
  cst_fbuf_u16le(out, 0);
  cst_fbuf_u16le(out, (unsigned)n);
  cst_fbuf_u16le(out, (unsigned)n);
  cst_fbuf_u32le(out, (uint32_t)cd_len);
  cst_fbuf_u32le(out, (uint32_t)cd_start);
  cst_fbuf_u16le(out, 0);   /* no archive comment */

  free(off); free(packed_n); free(crcs); free(methods); free(extras);
  return 0;

oom:
  free(off); free(packed_n); free(crcs); free(methods); free(extras);
  snprintf(err, err_sz, "out of memory");
  return -1;
}
