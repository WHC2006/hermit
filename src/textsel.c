#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* wcwidth */
#endif

#include "cst_textsel.h"
#include "os_compat.h"

#include <stdlib.h>
#include <string.h>
#include <wctype.h>

int cst_utf8_decode(const char *s, size_t avail, wchar_t *wc, size_t *eaten) {
  unsigned long cp = 0;
  int n;
  if (avail == 0)
    return -1;
  /* os_utf8_decode(), not mbrtowc(): the latter follows setlocale(), which on
   * Windows means the ANSI code page, so UTF-8 text would be decoded as GBK
   * and rendered as mojibake. */
  n = os_utf8_decode(s, avail, &cp);
  if (n <= 0) {
    /* Not a valid sequence: fall back to one raw byte, as before. */
    *wc = (wchar_t)(unsigned char)s[0];
    *eaten = 1;
    return 0;
  }
  *wc = (wchar_t)cp;
  *eaten = (size_t)n;
  return 0;
}

static int emoji_wide(unsigned long c);

/* East-Asian wide / fullwidth blocks. Also the fallback when libc cannot
 * answer: outside a UTF-8 locale wcwidth() returns -1 for every non-ASCII
 * character, and calling 中 one column wide lets the line overrun its panel. */
static int wide_cell(unsigned long c) {
  return (c >= 0x1100 &&
          (c <= 0x115f || c == 0x2329 || c == 0x232a ||
           (c >= 0x2e80 && c <= 0xa4cf && c != 0x303f) ||
           (c >= 0xac00 && c <= 0xd7a3) || (c >= 0xf900 && c <= 0xfaff) ||
           (c >= 0xfe10 && c <= 0xfe19) || (c >= 0xfe30 && c <= 0xfe6f) ||
           (c >= 0xff00 && c <= 0xff60) || (c >= 0xffe0 && c <= 0xffe6) ||
           (c >= 0x20000 && c <= 0x2fffd) || (c >= 0x30000 && c <= 0x3fffd))) ||
         emoji_wide(c);
}

/* Emoji blocks terminals draw two columns wide. glibc's wcwidth() still
 * answers 1 for most of them (the locale tables predate emoji 2.0), which
 * shifted selection and wrapping by a column per emoji. */
static int emoji_wide(unsigned long c) {
  return (c >= 0x1f000 && c <= 0x1faff) ||
         (c >= 0x2600 && c <= 0x27bf) || (c >= 0x231a && c <= 0x231b) ||
         (c >= 0x23e9 && c <= 0x23ec) || c == 0x23f0 || c == 0x23f3 ||
         (c >= 0x25fd && c <= 0x25fe) || c == 0x267f || c == 0x2693 ||
         c == 0x26a1 || (c >= 0x26aa && c <= 0x26ab) ||
         (c >= 0x26bd && c <= 0x26be) || (c >= 0x26c4 && c <= 0x26c5) ||
         c == 0x26ce || c == 0x26d4 || c == 0x26ea ||
         (c >= 0x26f2 && c <= 0x26f3) || c == 0x26f5 || c == 0x26fa ||
         c == 0x26fd || c == 0x2705 || (c >= 0x270a && c <= 0x270b) ||
         c == 0x2728 || c == 0x274c || c == 0x274e ||
         (c >= 0x2753 && c <= 0x2755) || c == 0x2757 ||
         (c >= 0x2795 && c <= 0x2797) || c == 0x27b0 || c == 0x27bf ||
         (c >= 0x2b1b && c <= 0x2b1c) || c == 0x2b50 || c == 0x2b55;
}

/* Zero-width code points that do occupy no column: joiners, variation
 * selectors, skin-tone modifiers, tag characters. */
static int zero_width(unsigned long c) {
  return (c >= 0x200b && c <= 0x200f) || (c >= 0x202a && c <= 0x202e) ||
         (c >= 0x2060 && c <= 0x2064) || (c >= 0xfe00 && c <= 0xfe0f) ||
         c == 0xfeff || (c >= 0xe0020 && c <= 0xe007f) ||
         (c >= 0xe0100 && c <= 0xe01ef) || (c >= 0x1f3fb && c <= 0x1f3ff);
}

int cst_wcwidth(wchar_t wc) {
  unsigned long c = (unsigned long)wc;
  if (c == 0)
    return 0;
  if (c < 32 || (c >= 0x7f && c < 0xa0))
    return -1;
  if (zero_width(c))
    return 0;
  if (emoji_wide(c))
    return 2;
#ifdef _WIN32
  return wide_cell(c) ? 2 : 1;
#else
  int w = wcwidth(wc);
  return w >= 0 ? w : (wide_cell(c) ? 2 : 1);
#endif
}

int cst_utf8_width(wchar_t wc) {
  int w = cst_wcwidth(wc);
  if (w < 0)
    return 1;
  return w;
}

int cst_editable_cp(unsigned long cp) {
  if (cp == 0 || cp > 0x10ffffUL)
    return 0;
  /* cst_wcwidth() returns -1 only for C0/C1 controls; printable chars,
   * combining marks, ZWJ, variation selectors and skin-tone modifiers are
   * >= 0 (zero for the zero-width ones) and must all survive. */
  return cst_wcwidth((wchar_t)cp) >= 0;
}

size_t cst_clean_paste_text(const char *in, size_t n, int single_line,
                            char *out, size_t out_cap, int *truncated) {
  if (truncated)
    *truncated = 0;
  if (!out || out_cap == 0)
    return 0;
  size_t o = 0;
  int tr = 0;
  for (size_t i = 0; i < n && in;) {
    unsigned char c = (unsigned char)in[i];
    if (c == '\r' || c == '\n') {
      if (c == '\r' && i + 1 < n && in[i + 1] == '\n')
        i++; /* CRLF folds into one line break */
      i++;
      if (o + 1 >= out_cap) {
        tr = 1;
        break;
      }
      out[o++] = single_line ? ' ' : '\n';
      continue;
    }
    if (c == '\t') {
      const char *rep = single_line ? " " : "    ";
      size_t rl = strlen(rep);
      if (o + rl >= out_cap) {
        tr = 1;
        break;
      }
      memcpy(out + o, rep, rl);
      o += rl;
      i++;
      continue;
    }
    if (c < 0x20 || c == 0x7f) {
      i++;
      continue;
    }
    unsigned long cp = 0;
    int dn = os_utf8_decode(in + i, n - i, &cp);
    if (dn <= 0) {
      i++; /* invalid UTF-8 byte */
      continue;
    }
    if (!cst_editable_cp(cp)) {
      i += (size_t)dn;
      continue;
    }
    if (o + (size_t)dn >= out_cap) {
      tr = 1;
      break;
    }
    memcpy(out + o, in + i, (size_t)dn);
    o += (size_t)dn;
    i += (size_t)dn;
  }
  out[o] = 0;
  if (truncated)
    *truncated = tr;
  return o;
}

/* Appends to a buffer, doubling capacity. */
static int tb_grow(char **b, size_t *cap, size_t need) {
  if (need + 1 <= *cap)
    return 1;
  size_t nc = *cap ? *cap : 32;
  while (nc < need + 1)
    nc *= 2;
  char *nb = realloc(*b, nc);
  if (!nb)
    return 0;
  *b = nb;
  *cap = nc;
  return 1;
}

int cst_tabs_to_spaces_from(const char *s, size_t n, int col, char **out) {
  if (!out)
    return -1;
  *out = NULL;
  if (!s || !n)
    return 0;
  size_t cap = n + 8, o = 0;
  char *b = malloc(cap);
  if (!b)
    return -1;
  int c = col > 0 ? col : 0;
  for (size_t i = 0; i < n;) {
    unsigned char ch = (unsigned char)s[i];
    if (ch == '\r') {
      i++;
      continue;
    }
    if (ch == '\t') {
      int adv = 8 - (c % 8);
      if (!tb_grow(&b, &cap, o + (size_t)adv)) {
        free(b);
        return -1;
      }
      memset(b + o, ' ', (size_t)adv);
      o += (size_t)adv;
      c += adv;
      i++;
      continue;
    }
    size_t copy = 1;
    if (ch == 0x1b) {
      size_t esc = cst_ansi_skip(s + i, n - i);
      if (esc)
        copy = esc; /* copied verbatim; escapes occupy no column */
      else
        c++;
    } else {
      wchar_t wc;
      size_t eaten = 1;
      if (cst_utf8_decode(s + i, n - i, &wc, &eaten) == 0 && eaten) {
        copy = eaten;
        c = wc == L'\n' ? 0 : c + cst_utf8_width(wc);
      } else {
        c++; /* invalid byte: copied as-is, one column */
      }
    }
    if (!tb_grow(&b, &cap, o + copy)) {
      free(b);
      return -1;
    }
    memcpy(b + o, s + i, copy);
    o += copy;
    i += copy;
  }
  b[o] = 0;
  *out = b;
  return 0;
}

size_t cst_ansi_skip(const char *s, size_t n) {
  if (n < 2 || (unsigned char)s[0] != 0x1b)
    return 0;
  if (s[1] == '[') {
    size_t i = 2;
    while (i < n) {
      unsigned char c = (unsigned char)s[i++];
      if (c >= 0x40 && c <= 0x7e)
        return i;
    }
    return 0;
  }
  return 2;
}

void cst_selbuf_free(cst_selbuf_t *b) {
  free(b->s);
  b->s = NULL;
  b->n = b->cap = 0;
}

static int selbuf_put(cst_selbuf_t *b, const char *p, size_t n) {
  if (b->n + n + 1 > b->cap) {
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->n + n + 1)
      nc *= 2;
    char *ns = realloc(b->s, nc);
    if (!ns)
      return -1;
    b->s = ns;
    b->cap = nc;
  }
  memcpy(b->s + b->n, p, n);
  b->n += n;
  b->s[b->n] = 0;
  return 0;
}

int cst_selbuf_putc(cst_selbuf_t *b, char c) { return selbuf_put(b, &c, 1); }

/* One drawn character: its bytes in the line and the columns it covers. */
typedef struct {
  size_t off, len;
  int col, width;
  wchar_t wc;
} cell_t;

/* Advances to the next drawn character of line, skipping escapes. */
static int next_cell(const char *line, size_t n, size_t *i, int *col,
                     cell_t *c) {
  while (*i < n) {
    size_t skip = cst_ansi_skip(line + *i, n - *i);
    if (skip) {
      *i += skip;
      continue;
    }
    size_t eaten;
    cst_utf8_decode(line + *i, n - *i, &c->wc, &eaten);
    c->off = *i;
    c->len = eaten;
    c->col = *col;
    c->width = cst_utf8_width(c->wc);
    *i += eaten;
    *col += c->width;
    return 1;
  }
  return 0;
}

int cst_textsel_append(cst_selbuf_t *b, const char *line, int indent, int c1,
                       int c2, int trim) {
  size_t n = line ? strlen(line) : 0, i = 0;
  size_t start = b->n;
  int col = indent;
  cell_t c;
  while (next_cell(line, n, &i, &col, &c)) {
    if (c2 >= 0 && c.col > c2)
      break;
    if (c.width == 0 || c.col + c.width - 1 < c1)
      continue;
    if (selbuf_put(b, line + c.off, c.len) < 0)
      return -1;
  }
  if (trim)
    while (b->n > start && b->s[b->n - 1] == ' ')
      b->s[--b->n] = 0;
  return 0;
}

static int is_word(wchar_t wc) {
  return iswalnum((wint_t)wc) || (wc < 128 && wc && strchr("_-./:@~%+=?&#$", (int)wc));
}

void cst_textsel_snap(const char *line, int indent, int *c1, int *c2) {
  size_t n = line ? strlen(line) : 0, i = 0;
  int x = indent;
  cell_t c;
  while (next_cell(line, n, &i, &x, &c)) {
    if (c.width < 2)
      continue;
    int last = c.col + c.width - 1;
    if (*c1 > c.col && *c1 <= last)
      *c1 = c.col;
    if (*c2 >= c.col && *c2 < last)
      *c2 = last;
  }
}

void cst_textsel_word(const char *line, int indent, int col, int *c1, int *c2) {
  *c1 = *c2 = col;
  size_t n = line ? strlen(line) : 0, i = 0;
  int x = indent;
  cell_t c;
  int run_start = -1, in_run = 0;
  while (next_cell(line, n, &i, &x, &c)) {
    if (c.width == 0)
      continue;
    int word = is_word(c.wc);
    if (word && !in_run)
      run_start = c.col;
    in_run = word;
    if (col >= c.col && col < c.col + c.width) {
      if (!word) {
        *c1 = c.col;
        *c2 = c.col + c.width - 1;
        return;
      }
      *c1 = run_start;
      *c2 = c.col + c.width - 1;
      cell_t d;
      while (next_cell(line, n, &i, &x, &d)) {
        if (d.width == 0)
          continue;
        if (!is_word(d.wc))
          break;
        *c2 = d.col + d.width - 1;
      }
      return;
    }
  }
}
