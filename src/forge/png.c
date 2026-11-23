/* The launcher icon: a PNG, written from scratch.
 *
 * A forged app needs its own icon so two apps forged from the same shell are
 * not identical in the launcher. The image is generated from the app id (a
 * hash drives the hue, so the icon is a function of the spec and therefore
 * reproducible), then encoded as a PNG with stored deflate blocks: no zlib,
 * no compressor, and the CRC-32s come from the same code the ZIP writer uses.
 */

#include "cst_forge.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** PNG is a big-endian format: every length and CRC is written MSB first. */
static int png_u32be(cst_fbuf_t *out, uint32_t v) {
  unsigned char b[4] = {(unsigned char)(v >> 24), (unsigned char)(v >> 16),
                        (unsigned char)(v >> 8), (unsigned char)v};
  return cst_fbuf_put(out, b, 4);
}

/** One PNG chunk: length, type, payload, CRC over type+payload. */
static int png_chunk(cst_fbuf_t *out, const char *type,
                     const unsigned char *data, size_t n) {
  if (png_u32be(out, (uint32_t)n) != 0) return -1;
  size_t crc_at = out->len;
  if (cst_fbuf_put(out, type, 4) != 0) return -1;
  if (n && cst_fbuf_put(out, data, n) != 0) return -1;
  uint32_t crc = cst_forge_crc32(0, out->p + crc_at, 4 + n);
  return png_u32be(out, crc);
}

int cst_forge_png_rgba(cst_fbuf_t *out, int w, int h,
                       const unsigned char *rgba, char *err, size_t err_sz) {
  char dummy[64];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!out || !rgba || w <= 0 || h <= 0 || w > 4096 || h > 4096) {
    snprintf(err, err_sz, "bad image dimensions");
    return -1;
  }

  static const unsigned char SIG[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a,
                                       0x0a};
  if (cst_fbuf_put(out, SIG, sizeof(SIG)) != 0) goto oom;

  /* IHDR: width, height, 8-bit, colour type 6 (RGBA), no interlace. */
  unsigned char ihdr[13];
  ihdr[0] = (unsigned char)(w >> 24);
  ihdr[1] = (unsigned char)(w >> 16);
  ihdr[2] = (unsigned char)(w >> 8);
  ihdr[3] = (unsigned char)w;
  ihdr[4] = (unsigned char)(h >> 24);
  ihdr[5] = (unsigned char)(h >> 16);
  ihdr[6] = (unsigned char)(h >> 8);
  ihdr[7] = (unsigned char)h;
  ihdr[8] = 8;
  ihdr[9] = 6;
  ihdr[10] = 0;
  ihdr[11] = 0;
  ihdr[12] = 0;
  if (png_chunk(out, "IHDR", ihdr, sizeof(ihdr)) != 0) goto oom;

  /* Raw scanlines with filter byte 0 in front of each. */
  size_t stride = (size_t)w * 4;
  size_t raw_n = (stride + 1) * (size_t)h;
  unsigned char *raw = malloc(raw_n);
  if (!raw) goto oom;
  for (int y = 0; y < h; y++) {
    unsigned char *dst = raw + (stride + 1) * (size_t)y;
    dst[0] = 0;
    memcpy(dst + 1, rgba + stride * (size_t)y, stride);
  }

  /* zlib stream: header, stored deflate blocks, Adler-32. */
  cst_fbuf_t z;
  cst_fbuf_init(&z);
  unsigned char zh[2] = {0x78, 0x01};
  if (cst_fbuf_put(&z, zh, sizeof(zh)) != 0) {
    free(raw);
    goto oom;
  }
  size_t off = 0;
  while (off < raw_n) {
    size_t chunk = raw_n - off;
    if (chunk > 65535) chunk = 65535;
    int last = (off + chunk == raw_n);
    if (cst_fbuf_u8(&z, last ? 1 : 0) != 0 || cst_fbuf_u16le(&z, (unsigned)chunk) != 0 ||
        cst_fbuf_u16le(&z, (unsigned)(~chunk & 0xffff)) != 0 ||
        cst_fbuf_put(&z, raw + off, chunk) != 0) {
      cst_fbuf_free(&z);
      free(raw);
      goto oom;
    }
    off += chunk;
  }
  uint32_t adler = cst_forge_adler32(1, raw, raw_n);
  free(raw);
  /* The adler32 trailer of a zlib stream is big-endian. */
  if (png_u32be(&z, adler) != 0) {
    cst_fbuf_free(&z);
    goto oom;
  }
  int rc = png_chunk(out, "IDAT", z.p, z.len);
  cst_fbuf_free(&z);
  if (rc != 0) goto oom;
  return png_chunk(out, "IEND", NULL, 0);

oom:
  snprintf(err, err_sz, "out of memory");
  return -1;
}

/* ── the generated icon ────────────────────────────────────────────── */

/** HSL to RGB, all in [0,1]. */
static void hsl_to_rgb(double h, double s, double l, double *r, double *g,
                       double *b) {
  if (s <= 0.0) {
    *r = *g = *b = l;
    return;
  }
  double q = l < 0.5 ? l * (1 + s) : l + s - l * s;
  double p = 2 * l - q;
  double t[3] = {h + 1.0 / 3.0, h, h - 1.0 / 3.0};
  double *o[3] = {r, g, b};
  for (int i = 0; i < 3; i++) {
    double x = t[i];
    if (x < 0) x += 1;
    if (x > 1) x -= 1;
    double v;
    if (x < 1.0 / 6.0) v = p + (q - p) * 6 * x;
    else if (x < 0.5) v = q;
    else if (x < 2.0 / 3.0) v = p + (q - p) * (2.0 / 3.0 - x) * 6;
    else v = p;
    *o[i] = v;
  }
}

static unsigned char to8(double v) {
  if (v <= 0) return 0;
  if (v >= 1) return 255;
  return (unsigned char)(v * 255.0 + 0.5);
}

int cst_forge_icon_png(cst_fbuf_t *out, const char *seed, int size) {
  if (!out || !seed || size < 16 || size > 1024) return -1;
  unsigned char digest[32];
  cst_forge_sha256(seed, strlen(seed), digest);

  /* The hash picks the hue; saturation and lightness are fixed so every
   * generated icon is legible on both light and dark launchers. */
  double hue = (double)digest[0] / 255.0;
  double sat = 0.55 + 0.25 * ((double)digest[1] / 255.0);
  double r, g, b;
  hsl_to_rgb(hue, sat, 0.52, &r, &g, &b);
  unsigned char fg[3] = {to8(r), to8(g), to8(b)};

  size_t stride = (size_t)size * 4;
  unsigned char *px = malloc(stride * (size_t)size);
  if (!px) return -1;

  /* A rounded square background in near-black, a filled disc, and a glyph
   * cut out of it: two bars whose angle comes from the hash, plus a hole in
   * the middle. All in floating point, so it scales to any size. */
  double c = (double)size / 2.0;
  double radius = size * 0.36;
  double corner = size * 0.22;
  double ang = (double)digest[2] / 255.0 * 3.14159265358979 * 2.0;

  for (int y = 0; y < size; y++) {
    for (int x = 0; x < size; x++) {
      unsigned char *o = px + stride * (size_t)y + (size_t)x * 4;
      double dx = x + 0.5 - c, dy = y + 0.5 - c;

      /* Rounded square: inside when both coordinates are within the corner
       * radius, or the nearest corner centre is. */
      double ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
      double lim = c - corner;
      int inside = 1;
      if (ax > lim && ay > lim) {
        double qx = ax - lim, qy = ay - lim;
        inside = qx * qx + qy * qy <= corner * corner;
      }
      if (!inside) {
        o[0] = o[1] = o[2] = o[3] = 0;
        continue;
      }

      /* Glyph: a rotated bar and a perpendicular one, minus a centre hole. */
      double u = dx * cos(ang) + dy * sin(ang);
      double v = -dx * sin(ang) + dy * cos(ang);
      double bar = size * 0.085;
      int on_bar = (u > -bar && u < bar && v > -radius * 0.72 &&
                    v < radius * 0.72) ||
                   (v > -bar && v < bar && u > -radius * 0.72 &&
                    u < radius * 0.72);
      double dist2 = dx * dx + dy * dy;
      int in_disc = dist2 <= radius * radius;
      double hole = size * 0.115;
      int in_hole = dist2 <= hole * hole;

      if (in_disc && !on_bar && !in_hole) {
        o[0] = fg[0];
        o[1] = fg[1];
        o[2] = fg[2];
        o[3] = 255;
      } else if (in_disc) {
        /* The cut-out shows the background through. */
        o[0] = 0x0a;
        o[1] = 0x0a;
        o[2] = 0x0a;
        o[3] = 255;
      } else {
        o[0] = 0x12;
        o[1] = 0x12;
        o[2] = 0x12;
        o[3] = 255;
      }
    }
  }

  char err[64];
  cst_fbuf_t png;
  cst_fbuf_init(&png);
  if (cst_forge_png_rgba(&png, size, size, px, err, sizeof(err)) != 0) {
    free(px);
    return -1;
  }
  free(px);
  /* The caller's buffer may be uninitialised, so reset rather than free it:
   * freeing would release a garbage pointer. */
  memset(out, 0, sizeof(*out));
  *out = png;
  return 0;
}
