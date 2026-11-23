/* Compiled AndroidManifest.xml: read, and rename in place.
 *
 * aapt2 turns the manifest into the binary XML format: a file header, a
 * string pool, then a tree of chunks (start element, attribute list, ...).
 * Every string an attribute points at is an index into that one pool.
 *
 * The forge builds its shell with fixed-length placeholder slots:
 *
 *     package="xyz.whcself.hermit.0000000000000000000000000000"
 *     android:label="................................"
 *
 * so a rename is not a recompilation but an overwrite of the UTF-16 payload
 * of two pool entries: the unit count stays the same, so every offset in the
 * file stays valid and the manifest keeps its size. That matters twice over:
 * nothing else in the archive has to move, and the v2 signing digest covers
 * the manifest as plain bytes.
 *
 * The other patched value, versionCode, is a raw int in the attribute, not a
 * pool entry, so it is a four-byte poke.
 */

#include "cst_forge.h"
#include "os_compat.h"

#include <stdio.h>
#include <string.h>

/* Chunk types from frameworks/base/libs/androidfw/ResourceTypes.h. */
#define CHUNK_STRING_POOL 0x0001
#define CHUNK_XML 0x0003
#define CHUNK_XML_START_ELEMENT 0x0102
#define CHUNK_XML_RESOURCE_MAP 0x0180

#define ATTR_SIZE 20
#define NO_ENTRY 0xffffffffu

static uint32_t ru32(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void wu32(unsigned char *p, uint32_t v) {
  p[0] = (unsigned char)v;
  p[1] = (unsigned char)(v >> 8);
  p[2] = (unsigned char)(v >> 16);
  p[3] = (unsigned char)(v >> 24);
}

static uint16_t ru16(const unsigned char *p) {
  return (uint16_t)((unsigned)p[0] | ((unsigned)p[1] << 8));
}

/** The decoded string pool: where each string lives, so a patch can tell
 *  whether the payload has room. */
typedef struct {
  size_t chunk_off;
  size_t chunk_size;
  size_t strings_off; /* first byte of string data */
  size_t count;
  int utf8;
} pool_t;

static int pool_read(const unsigned char *xml, size_t n, pool_t *p) {
  if (n < 8) return -1;
  if (ru16(xml) != CHUNK_XML) return -1;
  size_t at = ru16(xml + 2);
  /* The pool is conventionally the first chunk after the header. */
  if (at + 8 > n || ru16(xml + at) != CHUNK_STRING_POOL) at = 8;
  if (at + 28 > n || ru16(xml + at) != CHUNK_STRING_POOL) return -1;
  size_t size = ru32(xml + at + 4);
  if (at + size > n) return -1;
  p->chunk_off = at;
  p->chunk_size = size;
  p->count = ru32(xml + at + 8);
  p->utf8 = (ru32(xml + at + 16) & 0x100) != 0;
  size_t str_start = ru32(xml + at + 20);
  p->strings_off = at + str_start;
  if (p->count > (size - 28) / 4) return -1; /* offsets would not fit */
  if (p->strings_off > at + size) return -1;
  return 0;
}

/** The string at pool index i: pointer to its characters and their count,
 *  in the pool's own encoding (UTF-8 bytes or UTF-16 units). */
static int pool_get(const unsigned char *xml, size_t n, const pool_t *p,
                    uint32_t i, const unsigned char *end, size_t *len,
                    const unsigned char **data, int *is_utf8) {
  if (i >= p->count) return -1;
  size_t off = ru32(xml + p->chunk_off + 28 + i * 4);
  size_t at = p->strings_off + off;
  if (end < xml + n) end = xml + n;
  if (at >= (size_t)(end - xml)) return -1;
  if (p->utf8) {
    /* UTF-8 pool: UTF-16 length first (1-2 bytes), then the byte length. */
    size_t n16 = xml[at];
    if (n16 & 0x80) at += 2;
    else at += 1;
    if (at >= (size_t)(end - xml)) return -1;
    size_t nb = xml[at];
    if (nb & 0x80) {
      nb = ((nb & 0x7f) << 8) | xml[at + 1];
      at += 2;
    } else {
      at += 1;
    }
    if (at + nb > (size_t)(end - xml)) return -1;
    *len = nb;
    *data = xml + at;
    *is_utf8 = 1;
  } else {
    size_t units = ru16(xml + at);
    at += 2;
    if (at + units * 2 > (size_t)(end - xml)) return -1;
    *len = units;
    *data = xml + at;
    *is_utf8 = 0;
  }
  return 0;
}

/* ── UTF-8 ↔ UTF-16 ──────────────────────────────────────────────────
 *
 * A pool is UTF-16 unless it says otherwise, and every string the forge
 * writes goes through one. ASCII is the same in both encodings, which is why
 * a byte copy used to be enough — but a label is user text ("计算器"), and
 * copying its UTF-8 bytes into a UTF-16 slot is what put `è®¡ç®å¨` on the
 * launcher instead of the name.
 */

/** The value's cost in UTF-16 units, or (size_t)-1 when it is not valid
 *  UTF-8. A manifest slot counts units, not bytes: "计算器" is nine bytes
 *  and three units, and only the three have to fit. */
size_t cst_forge_utf16_units(const char *s) {
  size_t n = strlen(s), at = 0, units = 0;
  while (at < n) {
    unsigned long cp = 0;
    int used = os_utf8_decode(s + at, n - at, &cp);
    if (used == 0) return (size_t)-1;
    at += (size_t)used;
    units += cp >= 0x10000 ? 2 : 1;
  }
  return units;
}

/** Write `s` as UTF-16LE units, refusing to exceed `cap` of them. Returns
 *  the unit count, or (size_t)-1 when `s` is not valid UTF-8 or too long. */
static size_t utf16_write(const char *s, unsigned char *out, size_t cap) {
  size_t n = strlen(s), at = 0, units = 0;
  while (at < n) {
    unsigned long cp = 0;
    int used = os_utf8_decode(s + at, n - at, &cp);
    if (used == 0) return (size_t)-1;
    at += (size_t)used;
    unsigned long hi = cp, lo = 0;
    if (cp >= 0x10000) {
      unsigned long v = cp - 0x10000;
      hi = 0xD800u | (v >> 10);
      lo = 0xDC00u | (v & 0x3FFu);
    }
    if (units + (lo ? 2u : 1u) > cap) return (size_t)-1;
    out[units * 2] = (unsigned char)hi;
    out[units * 2 + 1] = (unsigned char)(hi >> 8);
    units++;
    if (lo) {
      out[units * 2] = (unsigned char)lo;
      out[units * 2 + 1] = (unsigned char)(lo >> 8);
      units++;
    }
  }
  return units;
}

/** A pool entry as UTF-8. Both encodings read out the same way: the callers
 *  compare attribute names and print the label, and neither should have to
 *  know which pool it read. A malformed sequence becomes U+FFFD, and a value
 *  too long for `out` is truncated on a character boundary. */
static int pool_get_c(const unsigned char *xml, size_t n, const pool_t *p,
                      uint32_t i, char *out, size_t out_sz) {
  size_t len;
  const unsigned char *data;
  int utf8;
  if (pool_get(xml, n, p, i, xml + n, &len, &data, &utf8) != 0) return -1;
  if (out_sz == 0) return -1;
  size_t o = 0;
  for (size_t k = 0; k < len;) {
    unsigned long cp;
    size_t used;
    if (utf8) {
      int got = os_utf8_decode((const char *)data + k, len - k, &cp);
      if (got == 0) {
        cp = 0xFFFD;
        used = 1;
      } else {
        used = (size_t)got;
      }
    } else {
      used = 1;
      cp = (unsigned long)data[k * 2] | ((unsigned long)data[k * 2 + 1] << 8);
      if (cp >= 0xD800 && cp <= 0xDBFF && k + 1 < len) {
        unsigned long lo = (unsigned long)data[(k + 1) * 2] |
                           ((unsigned long)data[(k + 1) * 2 + 1] << 8);
        if (lo >= 0xDC00 && lo <= 0xDFFF) {
          cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          used = 2;
        } else {
          cp = 0xFFFD;
        }
      } else if (cp >= 0xD800 && cp <= 0xDFFF) {
        cp = 0xFFFD; /* a lone surrogate half */
      }
    }
    k += used;
    char enc[4];
    int en = os_utf8_encode(cp, enc);
    if (en == 0) {
      enc[0] = (char)0xEF;
      enc[1] = (char)0xBF;
      enc[2] = (char)0xBD;
      en = 3;
    }
    if (o + (size_t)en + 1 > out_sz) break;
    memcpy(out + o, enc, (size_t)en);
    o += (size_t)en;
  }
  out[o] = 0;
  return 0;
}

/** Overwrite a pool string in place: a shorter value is written with a
 *  shorter length prefix, and the tail of the old string stays behind as
 *  unreferenced bytes inside the pool.
 *
 *  That is what makes the rename free. The pool chunk keeps its size, every
 *  offset in the manifest keeps its value, and nothing downstream (the
 *  archive's offsets, the v2 digest over the manifest) has to be recomputed.
 *  Padding instead would be wrong for the package name — a trailing space is
 *  not a legal package character — so the length prefix is what changes. */
static int pool_put(const unsigned char *xml, size_t n, const pool_t *p,
                    uint32_t i, const char *value) {
  if (i >= p->count) return -1;
  size_t off = ru32(xml + p->chunk_off + 28 + i * 4);
  size_t at = p->strings_off + off;
  if (at >= n) return -1;
  size_t vlen = strlen(value); /* bytes */
  size_t nunits = cst_forge_utf16_units(value);
  if (nunits == (size_t)-1) return -1; /* not UTF-8: refuse, never mojibake */
  unsigned char *dst = (unsigned char *)xml + at;

  if (p->utf8) {
    /* Two variable-width fields: the UTF-16 length, then the byte length.
     * A rewrite may not widen either, which bounds how much shorter the new
     * value can be while still fitting the prefix. */
    size_t u16_at = at, u16_w = (xml[at] & 0x80) ? 2 : 1;
    size_t byte_at = u16_at + u16_w;
    if (byte_at >= n) return -1;
    size_t byte_w = (xml[byte_at] & 0x80) ? 2 : 1;
    size_t cap = byte_w == 2 ? 0x7fff : 0x7f;
    if (vlen > cap) return -1;
    size_t u16_cap = u16_w == 2 ? 0x7fff : 0x7f;
    if (nunits > u16_cap) return -1;
    /* The first length counts UTF-16 units, the second bytes: they differ
     * for anything outside ASCII. */
    if (u16_w == 2) {
      dst[0] = (unsigned char)(0x80 | (nunits >> 8));
      dst[1] = (unsigned char)nunits;
    } else {
      dst[0] = (unsigned char)nunits;
    }
    unsigned char *bp = (unsigned char *)xml + byte_at;
    if (byte_w == 2) {
      bp[0] = (unsigned char)(0x80 | (vlen >> 8));
      bp[1] = (unsigned char)vlen;
    } else {
      bp[0] = (unsigned char)vlen;
    }
    memcpy((unsigned char *)xml + byte_at + byte_w, value, vlen);
    return 0;
  }

  /* UTF-16 pool: a 2-byte unit count, then the units.
   *
   * The platform's reader scans for a NUL terminator rather than trusting the
   * count, so the rewrite writes the value and then a terminator. What is
   * left of the old string stays behind as dead space inside the pool: no
   * other string starts inside it (a slot was sized for the longest value the
   * forge can produce) and every offset is unchanged. */
  if (at + 2 > n) return -1;
  size_t old_units = ru16(xml + at);
  /* `nunits == old_units` is allowed: the terminator overwrites the last unit,
   * and the last unit of the slot is one no reader of the old value needed
   * either. The comparison is in units rather than bytes, because units are
   * what the slot holds: "计算器" is nine UTF-8 bytes but three units. */
  if (nunits > old_units) return -1;
  if (nunits > 0x7fff) return -1;
  unsigned char *lenp = (unsigned char *)xml + at;
  lenp[0] = (unsigned char)nunits;
  lenp[1] = (unsigned char)(nunits >> 8);
  unsigned char *body = (unsigned char *)xml + at + 2;
  if (utf16_write(value, body, old_units) == (size_t)-1) return -1;
  /* The terminator is inside the slot: `body[nunits]` is the first unit past
   * the value, and the slot has at least that many. */
  body[nunits * 2] = 0;
  body[nunits * 2 + 1] = 0;
  return 0;
}

/* ── attribute walking ──────────────────────────────────────────────── */

typedef struct {
  const unsigned char *xml;
  size_t n;
  pool_t pool;
  const unsigned char *resmap; /* framework ids, indexed by name index */
  size_t resmap_n;
} axml_t;

static int axml_open(const unsigned char *xml, size_t n, axml_t *a) {
  memset(a, 0, sizeof(*a));
  a->xml = xml;
  a->n = n;
  if (pool_read(xml, n, &a->pool) != 0) return -1;
  /* The resource map maps an attribute's name index (as used by aapt2, which
   * emits indices into this table rather than into the string pool) to its
   * framework resource id. It only exists when the manifest uses one. */
  size_t at = a->pool.chunk_off + a->pool.chunk_size;
  while (at + 8 <= n) {
    uint16_t type = ru16(xml + at);
    size_t size = ru32(xml + at + 4);
    if (size < 8 || at + size > n) return -1;
    if (type == CHUNK_XML_RESOURCE_MAP) {
      a->resmap = xml + at + 8;
      a->resmap_n = (size - 8) / 4;
      break;
    }
    if (type == CHUNK_XML_START_ELEMENT) break; /* tree began without one */
    at += size;
  }
  return 0;
}

/* Framework attribute ids the forge cares about. */
#define ATTR_ID_LABEL 0x01010001u
#define ATTR_ID_VERSION_CODE 0x0101021bu
#define ATTR_ID_VERSION_NAME 0x0101021cu
#define ATTR_ID_ICON 0x01010002u

typedef struct {
  uint32_t name_idx;
  uint32_t name_res; /* from the resource map, or 0 */
  uint32_t raw;      /* value as a pool index */
  uint8_t type;
  uint32_t data;
} attr_t;

static int attr_at(const axml_t *a, const unsigned char *chunk, size_t off,
                   attr_t *out) {
  /* ResXMLTree_attribute: ns, name, rawValue, then Res_value (size, res0,
   * dataType, data). */
  const unsigned char *p = chunk + off;
  out->name_idx = ru32(p + 4);
  out->name_res = 0;
  if (a->resmap && out->name_idx < a->resmap_n)
    out->name_res = ru32(a->resmap + (size_t)out->name_idx * 4);
  out->raw = ru32(p + 8);
  out->type = p[15];
  out->data = ru32(p + 16);
  return 0;
}

/** The pool index an attribute's text lives at, or -1 when it is not a
 *  string. rawValue is the direct pool index; a typed string value carries
 *  the same index in `data`. */
static long attr_string(const attr_t *at) {
  if (at->raw != NO_ENTRY) return (long)at->raw;
  if (at->type == 0x03) return (long)at->data; /* TYPE_STRING */
  return -1;
}

/** Walk the tree. For each start element named `want`, hand its attribute
 *  list to `cb`. Returns -1 on a malformed tree. */
typedef int (*elem_cb)(const axml_t *a, const char *elem,
                       const unsigned char *attrs, size_t count, void *ctx);

static int axml_walk(const axml_t *a, elem_cb cb, void *ctx) {
  size_t at = a->pool.chunk_off + a->pool.chunk_size;
  while (at + 8 <= a->n) {
    uint16_t type = ru16(a->xml + at);
    size_t size = ru32(a->xml + at + 4);
    if (size < 8 || at + size > a->n) return -1;
    if (type == CHUNK_XML_START_ELEMENT) {
      if (size < 36) return -1;
      /* ResXMLTree_node is 16 bytes (chunk header, line, comment), then
       * ResXMLTree_attrExt: ns, name, attributeStart, attributeSize, count,
       * then id/class/style indices. Attributes begin `attributeStart` bytes
       * after the end of that 16-byte header. */
      uint32_t name_idx = ru32(a->xml + at + 20);
      uint16_t attr_start = ru16(a->xml + at + 24);
      uint16_t attr_size = ru16(a->xml + at + 26);
      uint16_t attr_count = ru16(a->xml + at + 28);
      if (attr_size != ATTR_SIZE) return -1;
      if (16 + (size_t)attr_start + (size_t)attr_count * attr_size > size)
        return -1;
      const unsigned char *attrs = a->xml + at + 16 + attr_start;
      char name[128];
      if (pool_get_c(a->xml, a->n, &a->pool, name_idx, name, sizeof(name)) !=
          0)
        return -1;
      int rc = cb(a, name, attrs, attr_count, ctx);
      if (rc != 0) return rc;
    }
    at += size;
  }
  return 0;
}

typedef struct {
  const char *elem;
  const char *attr;    /* attribute name to match, by string */
  uint32_t attr_id;    /* or by framework resource id, when non-zero */
  char *out;           /* reads */
  size_t out_sz;
  int32_t *out_int;    /* reads a raw int */
  const char *put;     /* writes */
  size_t put_max;
  int32_t put_int;
  int have_int;
  int patched;
  char err[160];
} match_t;

static int match_cb(const axml_t *a, const char *elem,
                    const unsigned char *attrs, size_t count, void *ctx) {
  match_t *m = ctx;
  if (strcmp(elem, m->elem) != 0) return 0;
  for (size_t i = 0; i < count; i++) {
    attr_t at;
    if (attr_at(a, attrs, i * ATTR_SIZE, &at) != 0) continue;
    int hit = 0;
    char aname[96];
    if (m->attr_id && at.name_res == m->attr_id) {
      hit = 1;
    } else if (m->attr) {
      if (at.name_res == 0 &&
          pool_get_c(a->xml, a->n, &a->pool, at.name_idx, aname,
                     sizeof(aname)) == 0 &&
          strcmp(aname, m->attr) == 0)
        hit = 1;
    }
    if (!hit) continue;
    if (m->out) {
      long idx = attr_string(&at);
      if (idx < 0) return 0;
      if (pool_get_c(a->xml, a->n, &a->pool, (uint32_t)idx, m->out, m->out_sz) !=
          0)
        return 0;
      m->patched = 1;
    }
    if (m->out_int) {
      *m->out_int = (int32_t)at.data;
      m->patched = 1;
    }
    if (m->put) {
      long idx = attr_string(&at);
      if (idx < 0) {
        snprintf(m->err, sizeof(m->err), "%s: not a string slot", m->attr);
        return -1;
      }
      /* The new value may use fewer units than the old one but never more:
       * the pool chunk does not grow, so an oversized value would spill over
       * the string that follows it. Compare in the pool's own units — bytes
       * for a UTF-8 pool, UTF-16 units otherwise — because that is what
       * `len` counts. */
      size_t len;
      const unsigned char *data;
      int utf8;
      if (pool_get(a->xml, a->n, &a->pool, (uint32_t)idx, a->xml + a->n, &len,
                   &data, &utf8) != 0)
        return -1;
      size_t vlen = strlen(m->put);
      size_t need = utf8 ? vlen : cst_forge_utf16_units(m->put);
      if (need == (size_t)-1) {
        snprintf(m->err, sizeof(m->err), "%s: not valid UTF-8", m->attr);
        return -1;
      }
      if (need > len) {
        snprintf(m->err, sizeof(m->err), "%s: %zu units does not fit the "
                 "%zu-unit slot", m->attr, need, len);
        return -1;
      }
      if (pool_put(a->xml, a->n, &a->pool, (uint32_t)idx, m->put) != 0) {
        snprintf(m->err, sizeof(m->err), "%s: slot write failed", m->attr);
        return -1;
      }
      m->patched = 1;
    }
    if (m->have_int) {
      /* versionCode lives in the attribute itself. */
      unsigned char *p = (unsigned char *)attrs + i * ATTR_SIZE;
      wu32(p + 16, (uint32_t)m->put_int);
      m->patched = 1;
    }
  }
  return 0;
}

int cst_forge_axml_info(const void *xml, size_t n, cst_axml_info_t *out) {
  if (!xml || !out) return -1;
  memset(out, 0, sizeof(*out));
  axml_t a;
  if (axml_open(xml, n, &a) != 0) return -1;

  match_t m;
  memset(&m, 0, sizeof(m));
  m.elem = "manifest";
  m.attr = "package";
  m.out = out->package;
  m.out_sz = sizeof(out->package);
  if (axml_walk(&a, match_cb, &m) != 0) return -1;

  memset(&m, 0, sizeof(m));
  m.elem = "application";
  m.attr_id = ATTR_ID_LABEL;
  m.out = out->label;
  m.out_sz = sizeof(out->label);
  axml_walk(&a, match_cb, &m);

  memset(&m, 0, sizeof(m));
  m.elem = "manifest";
  m.attr_id = ATTR_ID_VERSION_CODE;
  int32_t vc = 0;
  m.out_int = &vc;
  axml_walk(&a, match_cb, &m);
  out->version_code = vc;

  memset(&m, 0, sizeof(m));
  m.elem = "uses-sdk";
  m.attr_id = 0x0101020cu; /* minSdkVersion */
  int32_t min_sdk = 0;
  m.out_int = &min_sdk;
  axml_walk(&a, match_cb, &m);
  out->min_sdk = min_sdk;

  memset(&m, 0, sizeof(m));
  m.elem = "uses-sdk";
  m.attr_id = 0x01010270u; /* targetSdkVersion */
  int32_t target = 0;
  m.out_int = &target;
  axml_walk(&a, match_cb, &m);
  out->target_sdk = target;
  return 0;
}

int cst_forge_axml_patch(unsigned char *xml, size_t n, const char *pkg,
                         const char *label, int32_t version_code, char *err,
                         size_t err_sz) {
  char dummy[160];
  if (!err) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  if (!xml || !pkg) {
    snprintf(err, err_sz, "bad arguments");
    return -1;
  }
  err[0] = 0;
  axml_t a;
  if (axml_open(xml, n, &a) != 0) {
    snprintf(err, err_sz, "not a compiled manifest");
    return -1;
  }

  match_t m;
  memset(&m, 0, sizeof(m));
  m.elem = "manifest";
  m.attr = "package";
  m.put = pkg;
  if (axml_walk(&a, match_cb, &m) != 0) {
    snprintf(err, err_sz, "%s", m.err[0] ? m.err : "package slot not found");
    return -1;
  }
  if (!m.patched) {
    snprintf(err, err_sz, "manifest has no package attribute");
    return -1;
  }

  if (label && label[0]) {
    memset(&m, 0, sizeof(m));
    m.elem = "application";
    m.attr_id = ATTR_ID_LABEL;
    m.attr = "label";
    m.put = label;
    if (axml_walk(&a, match_cb, &m) != 0) {
      snprintf(err, err_sz, "%s", m.err[0] ? m.err : "label slot not found");
      return -1;
    }
    if (!m.patched) {
      snprintf(err, err_sz, "manifest has no android:label to rename");
      return -1;
    }
  }

  if (version_code > 0) {
    memset(&m, 0, sizeof(m));
    m.elem = "manifest";
    m.attr_id = ATTR_ID_VERSION_CODE;
    m.attr = "versionCode";
    m.put_int = version_code;
    m.have_int = 1;
    if (axml_walk(&a, match_cb, &m) != 0) {
      snprintf(err, err_sz, "%s", m.err[0] ? m.err : "versionCode not found");
      return -1;
    }
  }
  return 0;
}
