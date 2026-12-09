#ifndef SASHIDOWN_ENTITY_H
#define SASHIDOWN_ENTITY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The output of an inline HTML escape.  CommonMark's text rules are "escape
 * &, <, > and then decode the entity references that survive", so decoding and
 * escaping are one step: a decoded character is emitted verbatim (its bytes
 * are already the right characters), while a reference we do not decode falls
 * back to `&amp;`.
 *
 * Keeping the table here rather than in a header-only path is deliberate: the
 * table is data, so it is the same for the batch and streaming renderers, and
 * the CST state stays constant. */

/* An expansion is at most six bytes ("&bnequiv;" is "\u2261\u20e5"), so four
 * would be enough for every single code point and six covers the composed
 * forms the table actually contains. */
#define ENT_VALUE_MAX 8

struct entity_entry {
    const char *name;   /* without the leading '&' and trailing ';' */
    uint8_t     len;    /* bytes used in `utf8` */
    uint8_t     utf8[ENT_VALUE_MAX];
};

#include "entities.inc"

/* Longest reference CommonMark decodes is "&CounterClockwiseContourIntegral;";
 * a reference longer than the table's longest name cannot match, so the scan
 * is bounded by ENT_NAME_MAX plus the '&' and ';'. */
#define ENT_MAX_REF (ENT_NAME_MAX + 2)

/* Decode a numeric reference: `&#123;` and `&#x1F;`.
 * Returns bytes written to `out` (0 for a reference CommonMark rejects, in
 * which case the caller escapes the '&' and moves on by one byte). */
static inline size_t entity_numeric(const char *s, size_t n, unsigned long *cp)
{
    size_t i = 0;
    int hex = 0;
    unsigned long v = 0;
    size_t digits = 0;
    /* CommonMark's digit budgets: at most seven decimal digits and six hex
     * ones.  A longer run is not a reference at all ("&#12345678;" is text),
     * which is a different outcome from a reference that overflows, and that
     * one becomes U+FFFD. */
    size_t max_digits = 7;

    if (i < n && (s[i] == 'x' || s[i] == 'X')) {
        hex = 1;
        max_digits = 6;
        i++;
    }
    for (; i < n && digits < max_digits; i++, digits++) {
        unsigned char c = (unsigned char)s[i];
        unsigned long d;
        if (c >= '0' && c <= '9')
            d = (unsigned long)(c - '0');
        else if (hex && c >= 'a' && c <= 'f')
            d = (unsigned long)(c - 'a' + 10);
        else if (hex && c >= 'A' && c <= 'F')
            d = (unsigned long)(c - 'A' + 10);
        else
            break;
        v = v * (hex ? 16u : 10u) + d;
    }
    if (digits == 0)
        return 0;
    if (i >= n || s[i] != ';')
        return 0; /* CommonMark requires the semicolon */
    if (v == 0 || v > 0x10FFFFul || (v >= 0xD800ul && v <= 0xDFFFul))
        v = 0xFFFDul; /* U+FFFD REPLACEMENT CHARACTER, as CommonMark says */
    *cp = v;
    return i + 1; /* bytes consumed, including ';' */
}

static inline size_t entity_utf8(unsigned long cp, char out[ENT_VALUE_MAX])
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static inline int entity_name_cmp(const char *name, const char *s, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++) {
        unsigned char a = (unsigned char)name[i];
        unsigned char b = (unsigned char)s[i];
        if (a != b)
            return (int)a - (int)b;
        if (a == 0)
            return 0;
    }
    return name[len] == '\0' ? 0 : 1;
}

/* Decode the reference starting at the '&' at s[0].
 *
 * On success returns the number of input bytes consumed and writes up to 4
 * output bytes to `out`, setting *out_len.  Returns 0 when this is not a
 * reference CommonMark decodes; the caller then emits "&amp;".
 *
 * `n` need not reach the end of the reference: a reference is decoded only
 * when its terminating ';' is present in the bytes already received, which is
 * exactly the condition the streaming renderer can check without lookahead. */
static inline size_t entity_decode(const char *s, size_t n,
                                   char out[ENT_VALUE_MAX], size_t *out_len)
{
    if (n < 3 || s[0] != '&')
        return 0;

    if (s[1] == '#') {
        unsigned long cp = 0;
        size_t used = entity_numeric(s + 2, n - 2, &cp);
        if (!used)
            return 0;
        *out_len = entity_utf8(cp, out);
        return used + 2;
    }

    /* Named: bound the candidate by the table's longest name and look for the
     * ';' inside that window. */
    size_t lim = n - 1 < (size_t)ENT_NAME_MAX ? n - 1 : (size_t)ENT_NAME_MAX;
    size_t end = 0;
    for (size_t i = 1; i <= lim; i++) {
        if (s[i] == ';') {
            end = i;
            break;
        }
        unsigned char c = (unsigned char)s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                 || (c >= '0' && c <= '9');
        if (!ok)
            return 0;
    }
    if (!end)
        return 0;

    size_t nlen = end - 1;
    for (size_t lo = 0, hi = ENT_TABLE_LEN; lo < hi; ) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = entity_name_cmp(entity_table[mid].name, s + 1, nlen);
        if (cmp == 0) {
            size_t l = entity_table[mid].len;
            memcpy(out, entity_table[mid].utf8, l);
            *out_len = l;
            return end + 1;
        }
        if (cmp < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}

#endif /* SASHIDOWN_ENTITY_H */
