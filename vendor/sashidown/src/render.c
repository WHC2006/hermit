#include "fsm.h"
#include "table_stats.h"
#include "line_index.h"
#include "block_scan.h"
#include "render.h"
#include "entity.h"
#include <stdio.h>
#include <string.h>
#ifdef __SSE2__
#include <emmintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

static void html_escape(sashidown_ctx_t *ctx, const char *s, size_t n)
{
    size_t i = 0;
#ifdef __SSE2__
    const __m128i m_amp  = _mm_set1_epi8('&');
    const __m128i m_lt   = _mm_set1_epi8('<');
    const __m128i m_gt   = _mm_set1_epi8('>');
    const __m128i m_quot = _mm_set1_epi8('"');
    while (i + 16 <= n) {
        __m128i v     = _mm_loadu_si128((const __m128i *)(s + i));
        __m128i hit   = _mm_cmpeq_epi8(v, m_amp);
        hit = _mm_or_si128(hit, _mm_cmpeq_epi8(v, m_lt));
        hit = _mm_or_si128(hit, _mm_cmpeq_epi8(v, m_gt));
        hit = _mm_or_si128(hit, _mm_cmpeq_epi8(v, m_quot));
        int mask = _mm_movemask_epi8(hit);
        if (mask) {
            size_t pos = (unsigned)__builtin_ctz(mask);
            if (pos > 0)
                fsm_append_len(ctx, s + i, pos);
            i += pos;
            break;
        }
        fsm_append_len(ctx, s + i, 16);
        i += 16;
    }
#elif defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t m_amp  = vdupq_n_u8('&');
    const uint8x16_t m_lt   = vdupq_n_u8('<');
    const uint8x16_t m_gt   = vdupq_n_u8('>');
    const uint8x16_t m_quot = vdupq_n_u8('"');
    while (i + 16 <= n) {
        uint8x16_t v     = vld1q_u8((const uint8_t *)(s + i));
        uint8x16_t hit   = vceqq_u8(v, m_amp);
        hit = vorrq_u8(hit, vceqq_u8(v, m_lt));
        hit = vorrq_u8(hit, vceqq_u8(v, m_gt));
        hit = vorrq_u8(hit, vceqq_u8(v, m_quot));
        if (vmaxvq_u8(hit)) {
            uint8_t lanes[16];
            vst1q_u8(lanes, hit);
            size_t pos = 0;
            while (pos < 16 && !lanes[pos]) pos++;
            if (pos > 0)
                fsm_append_len(ctx, s + i, pos);
            i += pos;
            break;
        }
        fsm_append_len(ctx, s + i, 16);
        i += 16;
    }
#endif
    while (i < n) {
        size_t j = i;
        while (j < n) {
            unsigned char c = (unsigned char)s[j];
            if (unlikely(CH_HTML_ESCAPE[c]))
                break;
            j++;
        }
        if (j > i)
            fsm_append_len(ctx, s + i, j - i);
        if (j >= n)
            break;
        switch (s[j]) {
        case '&': fsm_append_lit(ctx, "&amp;"); break;
        case '<': fsm_append_lit(ctx, "&lt;"); break;
        case '>': fsm_append_lit(ctx, "&gt;"); break;
        case '"': fsm_append_lit(ctx, "&quot;"); break;
        default:  fsm_append(ctx, s[j]); break;
        }
        i = j + 1;
    }
}

typedef struct {
    uint8_t bold;
    uint8_t italic;
    uint8_t code;
    uint8_t latex;
    uint8_t strike;
    /* When both bold and italic are open, which one the other sits inside: 1
     * means the italic span was opened second, so it is the inner one.  The
     * bits alone cannot say, and closing in the wrong order nests the tags
     * inside out -- "**a*b***" versus "*a **b** c*" want opposite orders. */
    uint8_t order;
} inline_state_t;

static int render_inline_range(sashidown_ctx_t *ctx, const char *input, size_t len,
                               size_t start, size_t end, int escape_html,
                               inline_state_t *st, int flush);

static void inline_flush_open(sashidown_ctx_t *ctx, inline_state_t *st)
{
    if (st->bold)   { fsm_append_lit(ctx, "</strong>"); st->bold = 0; }
    if (st->italic) { fsm_append_lit(ctx, "</em>");     st->italic = 0; }
    if (st->code)   { fsm_append_lit(ctx, "</code>");  st->code = 0; }
    if (st->strike) { fsm_append_lit(ctx, "</del>");    st->strike = 0; }
}

static void inline_reset(inline_state_t *st)
{
    st->bold = st->italic = st->code = st->latex = st->strike = 0;
}

static void inline_load_from_state(sashidown_render_state_t *rs, inline_state_t *st)
{
    st->bold   = rs->inline_bold;
    st->italic = rs->inline_italic;
    st->code   = rs->inline_code;
    st->latex  = rs->inline_latex;
    st->strike = rs->inline_strike;
    st->order  = rs->inline_order;
}

static void inline_store_to_state(sashidown_render_state_t *rs, const inline_state_t *st)
{
    rs->inline_bold   = st->bold;
    rs->inline_italic = st->italic;
    rs->inline_code   = st->code;
    rs->inline_latex  = st->latex;
    rs->inline_strike = st->strike;
    rs->inline_order  = st->order;
}

/* The quote paragraph's own copy of the same five bits.  Kept apart from the
 * plain-paragraph registers above, which stay live for an ordinary paragraph
 * when the quote opener arrives. */
static void inline_load_bq_state(sashidown_render_state_t *rs, inline_state_t *st)
{
    st->bold   = rs->bq_inline_bold;
    st->italic = rs->bq_inline_italic;
    st->code   = rs->bq_inline_code;
    st->latex  = rs->bq_inline_latex;
    st->strike = rs->bq_inline_strike;
    st->order  = rs->bq_inline_order;
}

static void inline_store_bq_state(sashidown_render_state_t *rs, const inline_state_t *st)
{
    rs->bq_inline_bold   = st->bold;
    rs->bq_inline_italic = st->italic;
    rs->bq_inline_code   = st->code;
    rs->bq_inline_latex  = st->latex;
    rs->bq_inline_strike = st->strike;
    rs->bq_inline_order  = st->order;
}

/* Is `c` one of CommonMark's escapable ASCII punctuation bytes? */
static int in_punct_escapes(unsigned char c)
{
    return (c >= 0x21 && c <= 0x2F) || (c >= 0x3A && c <= 0x40)
           || (c >= 0x5B && c <= 0x60) || (c >= 0x7B && c <= 0x7E);
}

static int inline_ws(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v'
           || c == '\f';
}

/* CommonMark's flanking test for the delimiter run `input[i..j)`.
 *
 * A run can open a span when a non-space follows it and, if that byte is
 * punctuation, something space-or-punctuation precedes the run; it can close
 * one when a non-space precedes it under the mirror rule.  The run is asked
 * about the bytes of its own segment only: before the segment start and past
 * its end the neighbour is whitespace, which is the one-line-lookahead
 * reading of a delimiter at a line boundary.  Non-ASCII bytes (any UTF-8
 * continuation or lead byte) count as neither space nor punctuation, so
 * Chinese text behaves as letters -- the same approximation the reference
 * implementation makes, which is what keeps Contract 1 a statement about one
 * rule set. */
static void inline_flanking(const char *input, size_t start, size_t i, size_t j,
                            size_t end, int *can_open, int *can_close)
{
    unsigned char prev = i > start ? (unsigned char)input[i - 1] : (unsigned char)' ';
    unsigned char next = j < end ? (unsigned char)input[j] : (unsigned char)' ';
    int prev_ws = inline_ws(prev), next_ws = inline_ws(next);
    int prev_p = in_punct_escapes(prev), next_p = in_punct_escapes(next);
    *can_open  = !next_ws && (!next_p || prev_ws || prev_p);
    *can_close = !prev_ws && (!prev_p || next_ws || next_p);
}

/* Emit text with CommonMark's text rules: decode entity references, consume
 * backslash escapes, then escape what is left.  `attr` adds the quote escape an
 * attribute value needs.
 *
 * This is the shape every text run takes -- a paragraph line, a link title, an
 * image alt -- and it is one step rather than two because a decoded character
 * is emitted verbatim while a reference the table declines falls back to
 * "&amp;". */
static void text_range(sashidown_ctx_t *ctx, const char *s, size_t n, int attr)
{
    size_t i = 0;
    while (i < n) {
        if (s[i] == '\\' && i + 1 < n && in_punct_escapes((unsigned char)s[i + 1])) {
            /* A backslash escape in a title or destination: the punctuation is
             * literal, and the backslash that made it so is consumed. */
            unsigned char c = (unsigned char)s[i + 1];
            switch (c) {
            case '&': fsm_append_lit(ctx, "&amp;"); break;
            case '<': fsm_append_lit(ctx, "&lt;"); break;
            case '>': fsm_append_lit(ctx, "&gt;"); break;
            case '"':
                if (attr)
                    fsm_append_lit(ctx, "&quot;");
                else
                    fsm_append(ctx, '"');
                break;
            default:  fsm_append(ctx, (char)c); break;
            }
            i += 2;
            continue;
        }
        if (s[i] == '&') {
            char eb[ENT_VALUE_MAX];
            size_t el = 0;
            size_t used = entity_decode(s + i, n - i, eb, &el);
            if (used) {
                for (size_t k = 0; k < el; k++) {
                    switch (eb[k]) {
                    case '&': fsm_append_lit(ctx, "&amp;"); break;
                    case '<': fsm_append_lit(ctx, "&lt;"); break;
                    case '>': fsm_append_lit(ctx, "&gt;"); break;
                    case '"':
                        if (attr)
                            fsm_append_lit(ctx, "&quot;");
                        else
                            fsm_append(ctx, '"');
                        break;
                    default:  fsm_append(ctx, eb[k]); break;
                    }
                }
                i += used;
                continue;
            }
            fsm_append_lit(ctx, "&amp;");
            i++;
            continue;
        }
        size_t j = i;
        while (j < n && s[j] != '&'
               && !(s[j] == '\\' && j + 1 < n
                    && in_punct_escapes((unsigned char)s[j + 1])))
            j++;
        html_escape(ctx, s + i, j - i);
        i = j;
    }
}

static void url_attr_escape(sashidown_ctx_t *ctx, const char *s, size_t n)
{
    static const char HEX[] = "0123456789ABCDEF";
    size_t i = 0;
    while (i < n) {
        /* An entity reference in a destination is decoded first and its UTF-8
         * bytes are then percent-encoded, so "&auml;" becomes "%C3%A4" and not
         * a literal "&auml;" that the client would re-decode. */
        if (s[i] == '&') {
            char eb[ENT_VALUE_MAX];
            size_t el = 0;
            size_t used = entity_decode(s + i, n - i, eb, &el);
            if (used) {
                for (size_t k = 0; k < el; k++) {
                    unsigned char c = (unsigned char)eb[k];
                    if (c >= 0x80) {
                        char hex[3] = {'%', HEX[c >> 4], HEX[c & 0xF]};
                        fsm_append_len(ctx, hex, 3);
                    } else {
                        switch (c) {
                        case '&': fsm_append_lit(ctx, "&amp;"); break;
                        case '<': fsm_append_lit(ctx, "&lt;"); break;
                        case '>': fsm_append_lit(ctx, "&gt;"); break;
                        case '"': fsm_append_lit(ctx, "&quot;"); break;
                        default:  fsm_append(ctx, (char)c); break;
                        }
                    }
                }
                i += used;
                continue;
            }
            fsm_append_lit(ctx, "&amp;");
            i++;
            continue;
        }
        if (s[i] == '\\' && i + 1 < n && in_punct_escapes((unsigned char)s[i + 1])) {
            /* A backslash escape in a destination: the punctuation is literal
             * and the backslash that made it so is consumed. */
            unsigned char c = (unsigned char)s[i + 1];
            if (c >= 0x80) {
                char hex[3] = {'%', HEX[c >> 4], HEX[c & 0xF]};
                fsm_append_len(ctx, hex, 3);
            } else if (unlikely(CH_HTML_ESCAPE[c])) {
                switch (c) {
                case '&': fsm_append_lit(ctx, "&amp;"); break;
                case '<': fsm_append_lit(ctx, "&lt;"); break;
                case '>': fsm_append_lit(ctx, "&gt;"); break;
                case '"': fsm_append_lit(ctx, "&quot;"); break;
                default:  fsm_append(ctx, (char)c); break;
                }
            } else {
                fsm_append(ctx, (char)c);
            }
            i += 2;
            continue;
        }
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x80) {
            char hex[3] = {'%', HEX[c >> 4], HEX[c & 0xF]};
            fsm_append_len(ctx, hex, 3);
        } else if (unlikely(CH_HTML_ESCAPE[c])) {
            switch (c) {
            case '&': fsm_append_lit(ctx, "&amp;"); break;
            case '<': fsm_append_lit(ctx, "&lt;"); break;
            case '>': fsm_append_lit(ctx, "&gt;"); break;
            case '"': fsm_append_lit(ctx, "&quot;"); break;
            default:  fsm_append(ctx, (char)c); break;
            }
        } else {
            fsm_append(ctx, (char)c);
        }
        i++;
    }
}

static void url_attr_escape(sashidown_ctx_t *ctx, const char *s, size_t n);
/* An autolink body is a URL literal, not a Markdown destination: no backslash
 * escape and no entity reference is recognised inside it, so it is escaped
 * byte by byte and its non-ASCII bytes are percent-encoded. */
static void url_literal_escape(sashidown_ctx_t *ctx, const char *s, size_t n)
{
    static const char HEX[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x80) {
            char hex[3] = {'%', HEX[c >> 4], HEX[c & 0xF]};
            fsm_append_len(ctx, hex, 3);
        } else if (unlikely(CH_HTML_ESCAPE[c])) {
            switch (c) {
            case '&': fsm_append_lit(ctx, "&amp;"); break;
            case '<': fsm_append_lit(ctx, "&lt;"); break;
            case '>': fsm_append_lit(ctx, "&gt;"); break;
            case '"': fsm_append_lit(ctx, "&quot;"); break;
            default:  fsm_append(ctx, (char)c); break;
            }
        } else {
            fsm_append(ctx, (char)c);
        }
    }
}

static int render_autolink(sashidown_ctx_t *ctx, const char *input, size_t end,
                           size_t *pos)
{
    size_t i = *pos;
    if (i >= end || input[i] != '<')
        return 0;
    size_t start = i + 1;
    if (start + 7 > end) /* http:// minimum-ish */
        return 0;
    int is_url = (start + 7 <= end && memcmp(input + start, "http://", 7) == 0) ||
                 (start + 8 <= end && memcmp(input + start, "https://", 8) == 0) ||
                 (start + 7 <= end && memcmp(input + start, "mailto:", 7) == 0) ||
                 (start + 6 <= end && memcmp(input + start, "ftp://", 6) == 0);
    /* also allow bare <foo@bar> mailto style: contains @ and no spaces */
    size_t j = start;
    while (j < end && input[j] != '>' && input[j] != ' ' &&
           input[j] != '\n' && input[j] != '\r')
        j++;
    if (j >= end || input[j] != '>' || j == start)
        return 0;
    if (!is_url) {
        int has_at = 0;
        for (size_t k = start; k < j; k++) {
            if (input[k] == '@') has_at = 1;
            if (input[k] == '<' ) return 0;
        }
        if (!has_at)
            return 0;
    }
    fsm_append_lit(ctx, "<a href=\"");
    url_literal_escape(ctx, input + start, j - start);
    fsm_append_lit(ctx, "\">");
    html_escape(ctx, input + start, j - start);
    fsm_append_lit(ctx, "</a>");
    *pos = j + 1;
    return 1;
}

static int render_link(sashidown_ctx_t *ctx, const char *input, size_t len,
                       size_t *pos, int is_image)
{
    size_t i = *pos + 1;
    if (is_image) {
        if (i >= len || input[i] != '[')
            return 0;
        i++;
    }
    size_t text_start = i;
    /* A backslash escapes the next byte, so "\]" does not end the text and
     * "\"" does not end a title.  Scanning past an escape is what makes
     * `[link](/url "title \"quoted\"")` one link instead of text. */
    while (i < len && input[i] != ']') {
        if (input[i] == '\\' && i + 1 < len)
            i += 2;
        else
            i++;
    }
    if (i >= len || input[i] != ']') return 0;
    size_t text_end = i;
    i++;
    if (i >= len || input[i] != '(') return 0;
    i++;
    while (i < len && (input[i] == ' ' || input[i] == '\t')) i++;

    size_t url_start = i;
    size_t url_end;
    if (i < len && input[i] == '<') {
        url_start = ++i;
        i = block_scan_until_byte(input, len, i, '>');
        if (i >= len) return 0;
        url_end = i;
        i++;
    } else {
        while (i < len && input[i] != ')' && input[i] != ' ' &&
               input[i] != '\t' && input[i] != '\n' && input[i] != '"') {
            if (input[i] == '\\' && i + 1 < len)
                i += 2;
            else
                i++;
        }
        url_end = i;
    }
    while (i < len && (input[i] == ' ' || input[i] == '\t')) i++;

    size_t title_start = 0, title_end = 0;
    int has_title = 0;
    if (i < len && input[i] == '"') {
        title_start = ++i;
        while (i < len && input[i] != '"') {
            if (input[i] == '\\' && i + 1 < len)
                i += 2;
            else
                i++;
        }
        if (i >= len) return 0;
        title_end = i;
        has_title = 1;
        i++;
        while (i < len && (input[i] == ' ' || input[i] == '\t')) i++;
    }
    if (i >= len || input[i] != ')') return 0;

    if (is_image) {
        fsm_append_lit(ctx, "<img src=\"");
        url_attr_escape(ctx, input + url_start, url_end - url_start);
        fsm_append_lit(ctx, "\" alt=\"");
        text_range(ctx, input + text_start, text_end - text_start, 1);
        fsm_append(ctx, '"');
        if (has_title) {
            fsm_append_lit(ctx, " title=\"");
            text_range(ctx, input + title_start, title_end - title_start, 1);
            fsm_append(ctx, '"');
        }
        fsm_append_lit(ctx, " />");
    } else {
        fsm_append_lit(ctx, "<a href=\"");
        url_attr_escape(ctx, input + url_start, url_end - url_start);
        fsm_append(ctx, '"');
        if (has_title) {
            fsm_append_lit(ctx, " title=\"");
            text_range(ctx, input + title_start, title_end - title_start, 1);
            fsm_append(ctx, '"');
        }
        fsm_append_lit(ctx, ">");
        {
            inline_state_t link_st = {0, 0, 0, 0, 0, 0};
            render_inline_range(ctx, input, len, text_start, text_end, 1, &link_st, 1);
        }
        fsm_append_lit(ctx, "</a>");
    }
    *pos = i + 1;
    return 1;
}

static int render_inline_range(sashidown_ctx_t *ctx, const char *input, size_t len,
                               size_t start, size_t end, int escape_html,
                               inline_state_t *st, int flush)
{
    size_t i = start;
    (void)len;

    while (i < end) {
        if (st->latex) {
            size_t j = block_scan_until_byte(input, end, i, '$');
            if (j > i)
                fsm_append_len(ctx, input + i, j - i);
            if (j < end) {
                fsm_append(ctx, '$');
                st->latex = 0;
                i = j + 1;
            } else {
                i = j;
            }
            continue;
        }

        if (st->code) {
            /* Code-span content is text, not markup: no delimiter, entity or
             * autolink rule applies inside it, so the only work is the escape
             * of the three characters that would otherwise start markup.  The
             * quote is deliberately left alone -- cmark does, and a code span
             * is not an attribute value. */
            size_t j = block_scan_until_byte(input, end, i, '`');
            for (size_t k = i; k < j; k++) {
                switch (input[k]) {
                case '&': fsm_append_lit(ctx, "&amp;"); break;
                case '<': fsm_append_lit(ctx, "&lt;"); break;
                case '>': fsm_append_lit(ctx, "&gt;"); break;
                default:  fsm_append(ctx, input[k]); break;
                }
            }
            if (j < end) {
                fsm_append_lit(ctx, "</code>");
                st->code = 0;
                i = j + 1;
            } else {
                i = j;
            }
            continue;
        }

        unsigned char ch = (unsigned char)input[i];

        if (likely((ch & 0x80) == 0)) {
            size_t j = block_scan_plain_ascii(input, end, i);
            if (j > i) {
                fsm_append_len(ctx, input + i, j - i);
                i = j;
                if (i >= end)
                    break;
                ch = (unsigned char)input[i];
            }
        } else {
            size_t j = block_scan_utf8_run(input, end, i);
            if (j > i) {
                fsm_append_len(ctx, input + i, j - i);
                i = j;
                continue;
            }
        }

        {
            static const void *dispatch[256] = {
                ['$'] = &&lbl_dollar,
                ['!'] = &&lbl_bang,
                ['['] = &&lbl_bracket,
                ['*'] = &&lbl_star,
                ['_'] = &&lbl_underscore,
                ['`'] = &&lbl_backtick,
                ['~'] = &&lbl_tilde,
                ['\\'] = &&lbl_escape,
                ['&'] = &&lbl_html,
                ['<'] = &&lbl_lt,
                ['>'] = &&lbl_html,
                ['"'] = &&lbl_html,
            };
            const void *target = dispatch[ch];
            if (target) goto *target;
            goto lbl_default;

        lbl_dollar:
            if (i + 1 < end && input[i + 1] == '$') {
                size_t j = block_scan_until_2byte(input, end, i + 2, '$', '$');
                if (j < end) j += 2;
                fsm_append_len(ctx, input + i, j - i);
                i = j;
                continue;
            }
            fsm_append(ctx, '$');
            st->latex = 1;
            i++;
            continue;

        lbl_bang:
            if (i + 1 < end && input[i + 1] == '[') {
                if (render_link(ctx, input, end, &i, 1))
                    continue;
            }
            goto lbl_default;

        lbl_bracket:
            /* Links resolve within the current line: scanning past `end`
             * would make batch and stream output depend on how much of
             * the next lines has arrived. */
            if (render_link(ctx, input, end, &i, 0))
                continue;
            goto lbl_default;

        lbl_star:
        lbl_underscore: {
            /* The run is what CommonMark calls a delimiter run: one or two of
             * the byte (a longer run is read as a two-byte run and the rest
             * follows), and it only toggles anything when its flanking allows
             * it.  "2*3*4" and "a_b_c" are text; "*x*" and "__x__" are not. */
            int underscore = (input[i] == '_');
            size_t j = (i + 1 < end && input[i + 1] == input[i]) ? i + 2 : i + 1;
            int bold_run = (j == i + 2);
            int can_open = 0, can_close = 0, left, right, prev_p, next_p;
            inline_flanking(input, start, i, j, end, &can_open, &can_close);
            if (underscore) {
                /* The `_` form refuses to open where it could also close and
                 * refuses to close where it could also open, unless the
                 * neighbouring byte is punctuation: that is what keeps
                 * intraword underscores literal. */
                left  = can_open;
                right = can_close;
                prev_p = in_punct_escapes(i > start ? (unsigned char)input[i - 1]
                                                    : (unsigned char)' ');
                next_p = in_punct_escapes(j < end ? (unsigned char)input[j]
                                                  : (unsigned char)' ');
                can_open  = left && (!right || prev_p);
                can_close = right && (!left || next_p);
            }
            if (bold_run) {
                if (st->bold) {
                    if (can_close) {
                        /* Close the inner span first when it is the other one:
                         * "**a*b***" has the em inside the strong, while
                         * "*a **b** c*" has it outside, and closing in the
                         * wrong order nests the tags inside out. */
                        size_t k = j;
                        if (st->italic && st->order) {
                            fsm_append_lit(ctx, "</em>");
                            st->italic = 0;
                            if (k < end && input[k] == input[i])
                                k++;
                        }
                        fsm_append_lit(ctx, "</strong>");
                        st->bold = 0;
                        i = k;
                        continue;
                    }
                } else if (can_open) {
                    fsm_append_lit(ctx, "<strong>");
                    st->bold = 1;
                    if (st->italic)
                        st->order = 0;  /* the em was there first: it is outer */
                    i = j;
                    continue;
                }
                fsm_append_len(ctx, input + i, j - i);
                i = j;
                continue;
            }
            if (st->italic) {
                if (can_close) {
                    size_t k = j;
                    if (st->bold && !st->order) {
                        /* The strong span sits inside this em. */
                        fsm_append_lit(ctx, "</strong>");
                        st->bold = 0;
                        if (k < end && input[k] == input[i])
                            k++;
                    }
                    fsm_append_lit(ctx, "</em>");
                    st->italic = 0;
                    i = k;
                    continue;
                }
            } else if (can_open) {
                fsm_append_lit(ctx, "<em>");
                st->italic = 1;
                if (st->bold)
                    st->order = 1;  /* the strong was there first: it is outer */
                i = j;
                continue;
            }
            fsm_append_len(ctx, input + i, j - i);
            i = j;
            continue;
        }

        lbl_tilde:
            if (i + 1 < end && input[i + 1] == '~') {
                if (st->strike) {
                    fsm_append_lit(ctx, "</del>");
                    st->strike = 0;
                } else {
                    fsm_append_lit(ctx, "<del>");
                    st->strike = 1;
                }
                i += 2;
                continue;
            }
            goto lbl_default;

        lbl_escape:
            if (i + 1 < end) {
                unsigned char next = (unsigned char)input[i + 1];
                /* CommonMark: any ASCII punctuation can be escaped */
                if ((next >= 0x21 && next <= 0x2F) ||
                    (next >= 0x3A && next <= 0x40) ||
                    (next >= 0x5B && next <= 0x60) ||
                    (next >= 0x7B && next <= 0x7E)) {
                    if (escape_html && CH_HTML_ESCAPE[next]) {
                        switch (next) {
                        case '&': fsm_append_lit(ctx, "&amp;"); break;
                        case '<': fsm_append_lit(ctx, "&lt;"); break;
                        case '>': fsm_append_lit(ctx, "&gt;"); break;
                        case '"': fsm_append_lit(ctx, "&quot;"); break;
                        default:  fsm_append(ctx, (char)next); break;
                        }
                    } else {
                        fsm_append(ctx, (char)next);
                    }
                    i += 2;
                    continue;
                }
            }
            fsm_append(ctx, '\\');
            i++;
            continue;

        lbl_backtick:
            fsm_append_lit(ctx, "<code>");
            st->code = 1;
            i++;
            continue;

        lbl_lt:
            if (render_autolink(ctx, input, end, &i))
                continue;
            /* Raw inline HTML: a tag, comment, PI, declaration or CDATA that
             * lies entirely on this line is copied verbatim, exactly as
             * CommonMark's raw-inline rule says. */
            {
                size_t hl = block_inline_html(input + i, end - i);
                if (hl) {
                    fsm_append_len(ctx, input + i, hl);
                    i += hl;
                    continue;
                }
            }
            /* fallthrough to html escape */
        lbl_html:
            if (escape_html) {
                if (ch == '&') {
                    /* A reference is decoded, not escaped: &#42; is a '*' and
                     * must not become a delimiter, so this runs before the
                     * inline rules ever see the expansion.  A reference whose
                     * ';' has not arrived yet is escaped as '&' for now and
                     * re-read when the rest of it lands. */
                    char eb[ENT_VALUE_MAX];
                    size_t el = 0;
                    size_t used = entity_decode(input + i, end - i, eb, &el);
                    if (used) {
                        /* The expansion is text, so it is escaped like text:
                         * "&amp;" decodes to '&' and must then come out as
                         * "&amp;" again, while "&copy;" is a plain U+00A9. */
                        for (size_t k = 0; k < el; k++) {
                            switch (eb[k]) {
                            case '&': fsm_append_lit(ctx, "&amp;"); break;
                            case '<': fsm_append_lit(ctx, "&lt;"); break;
                            case '>': fsm_append_lit(ctx, "&gt;"); break;
                            case '"': fsm_append_lit(ctx, "&quot;"); break;
                            default:  fsm_append(ctx, eb[k]); break;
                            }
                        }
                        i += used;
                        continue;
                    }
                    fsm_append_lit(ctx, "&amp;");
                    i++;
                    continue;
                }
                switch (ch) {
                case '<': fsm_append_lit(ctx, "&lt;"); break;
                case '>': fsm_append_lit(ctx, "&gt;"); break;
                case '"': fsm_append_lit(ctx, "&quot;"); break;
                default:  fsm_append(ctx, (char)ch); break;
                }
                i++;
                continue;
            }
            /* fallthrough */

        lbl_default:
            fsm_append(ctx, (char)ch);
            i++;
        }
    }

    if (flush)
        inline_flush_open(ctx, st);

    return 0;
}

static void render_table_row_at(sashidown_ctx_t *ctx, const char *input,
                                size_t len, size_t pos, size_t le,
                                int cols, int is_header);
static void table_close(sashidown_render_state_t *state, sashidown_ctx_t *ctx);
static int render_table_body_continue(sashidown_ctx_t *ctx,
                                      sashidown_render_state_t *state,
                                      const char *input, size_t len,
                                      size_t *pos_io, size_t stop, int is_final);
static int try_open_table(sashidown_ctx_t *ctx, sashidown_render_state_t *state,
                          block_env_t *env, const char *input, size_t len,
                          size_t pos, size_t le, size_t stop, int is_final,
                          size_t *pos_out);
static int render_codeblock(sashidown_ctx_t *ctx, const char *input, size_t len,
                            size_t *pos, block_env_t *nest,
                            const line_info_t *open_li,
                            size_t stop, int is_final,
                            sashidown_render_state_t *state);
/* An HTML block line is copied verbatim: CommonMark emits raw HTML unchanged,
 * so no escaping, no inline rules apply -- and the line keeps its newline even
 * at end of input, because an HTML block is a run of lines rather than a
 * paragraph whose last line ends the document. */
static void render_html_line(sashidown_ctx_t *ctx, const char *input,
                             size_t start, size_t le)
{
    if (le > start)
        fsm_append_len(ctx, input + start, le - start);
    fsm_append(ctx, '\n');
}

static int render_latex_block_multiline(sashidown_ctx_t *ctx, const char *input,
                                        size_t len, size_t *pos,
                                        block_env_t *nest, size_t stop,
                                        int is_final,
                                        sashidown_render_state_t *state);

/* ---- bounded container nesting ------------------------------------------
 *
 * An item's content is a block container in CommonMark, so "- a" then "  - b"
 * is a list inside the item, not two flat items.  L0 models this with a
 * constant-size stack of saved registers: pushing a frame stashes the flat
 * state, popping it closes the nested blocks and restores the outer ones.  The
 * nested lines are *dedented* into the frame's margin -- not copied, only
 * skipped -- so the same block loop renders them and no second machine exists.
 *
 * The decision "does the next line still belong to the frame" is the current
 * line's indent column against the frame's margin: one line of lookahead, so
 * Theorem 1's bound is unchanged, and the depth bound keeps the state finite.
 */

/* First byte of the line at `pos` once up to `cols` indent columns are
 * dropped.  A no-op at the top level, so nothing below changes there. */
static size_t block_dedent_start(const char *input, size_t len, size_t pos,
                                 size_t cols)
{
    size_t i = pos, col = 0;
    while (i < len && col < cols) {
        if (input[i] == ' ') {
            col += 1;
        } else if (input[i] == '\t') {
            col += 4 - (col % 4);
        } else {
            break;
        }
        i++;
    }
    return i;
}

static void block_nest_push(block_env_t *env, size_t off, size_t cols,
                            int quote, int wrap)
{
    struct block_nest *f;
    /* Every caller tests the bound, so the branch is unreachable; it is here so
     * that a caller that forgets the test renders flat instead of writing past
     * the frame array into the renderer's own stack frame. */
    if (env->nest_depth >= MAX_NEST_DEPTH)
        return;
    f = &env->nest[env->nest_depth];
    f->ul = env->ul;
    f->ol = env->ol;
    f->bq = env->bq;
    f->para = env->para;
    f->li_open = env->li_open;
    f->li_tight = env->li_tight;
    f->li_hard_break = env->li_hard_break;
    f->li_has_text = env->li_has_text;
    f->li_indent = env->li_indent;
    f->bq_para = env->bq_para;
    f->bq_lazy = env->bq_lazy;
    f->bq_hard_break = env->bq_hard_break;
    f->ol_delim = env->ol_delim;
    f->ul_marker = env->ul_marker;
    f->nest_off = off;
    f->nest_fline = 0;
    f->nest_first = 0;
    /* A frame starts with no paragraph open: `nest_open` is what allows a lazy
     * continuation into it, and only a line that reaches its margin sets it. */
    f->nest_open = 0;
    /* `cols` is the margin measured inside the *current* nested document, so
     * the frame records it added to the strip already applied.  Two levels of
     * a list are then two absolute columns, which is what block_nest_pos and
     * block_nest_holds walk. */
    f->nest_cols = (uint8_t)(env->nest_abs + cols > 255 ? 255
                                                       : env->nest_abs + cols);
    f->nest_quote = (uint8_t)quote;
    f->nest_wrap = (uint8_t)wrap;
    env->nest_abs = f->nest_cols;
    env->nest_depth++;
    /* The nested document starts with no block open.  The outer <li> or
     * <blockquote> stays open in the frame, so the nested container lands
     * inside it. */
    env->ul = env->ol = env->bq = env->para = 0;
    env->li_open = env->li_tight = env->li_has_text = 0;
    env->li_hard_break = 0;
    env->bq_para = env->bq_lazy = 0;
    env->bq_hard_break = 0;
}

/* A frame pushed from an item's own first line: the nested document begins at
 * `first` on the line that starts at `fline`, and only that one line is read
 * from the byte offset -- the lines after it are the ordinary column dedent of
 * `cols`.  This is the same rule the reference implementation applies when it
 * renders an item whose first line opens a container ("- - foo"). */
static void block_nest_push_first(block_env_t *env, size_t cols, int quote,
                                  int wrap, size_t fline, size_t first)
{
    block_nest_push(env, 0, cols, quote, wrap);
    env->nest[env->nest_depth - 1].nest_fline = fline;
    env->nest[env->nest_depth - 1].nest_first = first;
    /* A push from inside a line (the remainder after a "$$" block closed)
     * consumes up to the nested document's first byte: reading the marker
     * again would push one more frame on the same bytes. */
    if (fline > 0 && env->nest_cur < first)
        env->nest_cur = first;
}

static void block_nest_pop(block_env_t *env, sashidown_ctx_t *ctx,
                           sashidown_render_state_t *state);


static int block_line_is_blank(const char *input, size_t len, size_t pos,
                               size_t le);

/* Reading a line inside the innermost frame.
 *
 * A frame records how to get from the *source* line to the line its container
 * would have: a quote level strips "> " (no columns, the marker is a byte), a
 * list level strips the item's padding (columns).  Frames compose -- three
 * levels of "> " is a strip of three markers -- so both the "where does this
 * line start" question and the "does it still belong" question walk the stack
 * outermost first.  At depth 0 every helper returns its input, so the flat
 * path stays byte-identical.
 */
static size_t block_nest_pos(const block_env_t *env, const char *input,
                             size_t len, size_t pos)
{
    size_t d, i = pos, prev = 0;
    /* Every caller slices `line_end - pos` from the result, so a position past
     * the current line's end would underflow those sizes.  A frame's margin
     * can sit exactly at the newline (a marker line with nothing after it, or
     * a first-line offset that points at the line end): the nested document is
     * then empty on this line, and the cursor stops at the newline. */
    size_t line_end = pos;
    while (line_end < len && input[line_end] != '\n')
        line_end++;
    /* A position inside a line (after a math block closed mid-line) is not a
     * line the frames can strip: the container already accepted the line when
     * it started, so the remainder is read where the cursor left off -- which
     * is past a marker a frame was just pushed on. */
    if (pos > 0 && input[pos - 1] != '\n') {
        size_t cur = env->nest_cur > pos ? env->nest_cur : pos;
        return cur > line_end ? line_end : cur;
    }
    for (d = 0; d < env->nest_depth; d++) {
        const struct block_nest *f = &env->nest[d];
        size_t e = i;
        while (e < len && input[e] != '\n')
            e++;
        if (f->nest_first && i == f->nest_fline) {
            /* The frame's first line carries the nested document at a byte
             * offset, not at a margin: "- - foo" starts the inner document at
             * the second '-'.  Deeper frames measure their columns from the
             * same offset, exactly as they would from a stripped margin. */
            i = f->nest_first;
            prev = f->nest_cols;
            continue;
        }
        if (f->nest_quote) {
            /* A quote frame strips the marker, not an indent: a line with no
             * '>' is a lazy continuation and keeps every byte, so "    3."
             * inside a quote stays item text instead of becoming a list. */
            size_t col = 0;
            size_t s = i;
            while (s < e && col < 3 && input[s] == ' ') {
                s++;
                col++;
            }
            if (s < e && input[s] == '>') {
                s++;
                if (s < e && input[s] == ' ')
                    s++;
                i = s;
            }
        } else {
            /* `nest_cols` is a column of the *source* line, so each level
             * strips the difference to the level above it. */
            size_t want = (size_t)f->nest_cols > prev
                              ? (size_t)f->nest_cols - prev
                              : 0;
            size_t col = 0;
            while (i < e && col < want) {
                if (input[i] == ' ') {
                    col += 1;
                } else if (input[i] == '\t') {
                    col += 4 - (col % 4);
                } else {
                    break;
                }
                i++;
            }
            prev += want;
        }
    }
    return i > line_end ? line_end : i;
}

/* Does the source line at `pos` still belong to the innermost frame?  Strip
 * every enclosing frame in turn and require each level's margin to be reached.
 * A blank line belongs to every open container -- it ends their *paragraphs*,
 * which the flat rules below already handle, but only a line that leaves the
 * margin ends the container itself.
 *
 * The rule must also accept the line that *pushed* the frame, or the loop
 * would pop and re-push at the same position forever; a quote frame is happy
 * with anything its own stripped text makes into a quote line or paragraph. */
/* Does the container opened on the line d[p:e] hold a paragraph, i.e. is
 * there text under it once its own openers are peeled?  "-" and ">" alone are
 * containers with nothing to continue, so a following unindented line starts a
 * new block instead of joining one lazily.  Recursion is bounded by the line
 * length and the nesting depth. */
static int block_open_has_para(sashidown_ctx_t *ctx, block_env_t *env,
                               const char *input, size_t len, size_t p,
                               size_t le);
/* End of the run of lines the innermost frame still owns, starting at `pos`.
 * A multi-line block (fence, math) opened inside a container stops there: the
 * container's run *is* the nested document, so a line that leaves the margin
 * ends the block rather than becoming its content. */
static size_t block_nest_run_end(sashidown_ctx_t *ctx, block_env_t *env,
                                 const char *input, size_t len, size_t pos);
/* The item's own first line can open a container ("- - foo", "- > foo",
 * "- ```").  Push a frame at the item's content column and return 1 so the
 * line is read again as the nested document's first line; 0 leaves the item
 * as plain text. */
static int block_item_nests(sashidown_ctx_t *ctx, block_env_t *env,
                            const char *input, size_t len,
                            size_t line_start, size_t content_start,
                            size_t le, uint8_t indent);

static int block_nest_holds(sashidown_ctx_t *ctx, block_env_t *env,
                            const char *input, size_t len, size_t pos,
                            size_t le)
{
    size_t d, i = pos, prev = 0;
    if (!env->nest_depth)
        return 1;
    /* A position inside a line (after a math block closed mid-line) cannot
     * leave a margin it never crossed: the container accepted the line when it
     * started, so the remainder belongs to it.  It leaves no paragraph open
     * either -- the reference computes the container's run before it renders
     * the opener line, so nothing on that line makes a following unindented
     * line a lazy continuation. */
    if (pos > 0 && input[pos - 1] != '\n')
        return 1;
    /* A line of spaces is blank here, not item text: the reference asks
     * `text_end(line) == start`, so " $$" and " " are the same empty line and
     * a whitespace-only line inside a nested math block keeps its newline
     * instead of ending the container's run. */
    if (block_text_end(input, pos, le) == pos) {
        /* A blank line ends every level's paragraph but leaves the containers
         * open: only a line that leaves the margin ends a container. */
        for (d = 0; d < env->nest_depth; d++)
            env->nest[d].nest_open = 0;
        return 1;
    }
    for (d = 0; d < env->nest_depth; d++) {
        struct block_nest *g = &env->nest[d];
        size_t j = i, col = 0;
        int reached = 0;
        if (g->nest_first && i == g->nest_fline) {
            /* The line that pushed this frame is reached by construction: the
             * nested document starts at its content byte, whatever the outer
             * marker looked like.  Treating it as "not reached" would pop and
             * re-push the frame on the same line forever.
             *
             * It also leaves no paragraph open: it is the run's first line, so
             * a following unindented line starts a new block instead of joining
             * one lazily -- "1. * 42" then "|" keeps "|" outside the list,
             * which is what the reference gets by starting its run with
             * `opened = False`. */
            g->nest_open = 0;
            i = g->nest_first;
            prev = g->nest_cols;
            continue;
        }
        if (g->nest_quote) {
            size_t s = j;
            while (s < le && col < 3 && input[s] == ' ') {
                s++;
                col++;
            }
            if (s < le && input[s] == '>') {
                s++;
                if (s < le && input[s] == ' ')
                    s++;
                reached = 1;
                j = s;
            }
        } else {
            size_t want = (size_t)g->nest_cols > prev
                              ? (size_t)g->nest_cols - prev
                              : 0;
            while (j < le && col < want) {
                if (input[j] == ' ') {
                    col += 1;
                } else if (input[j] == '\t') {
                    col += 4 - (col % 4);
                } else {
                    break;
                }
                j++;
            }
            prev += want;
            reached = (col >= want);
        }
        if (reached) {
            /* The line reaches this container's margin, so it decides whether
             * the container now holds an open paragraph -- the same bit the
             * reference implementation calls `opened`, computed by the same
             * rule: a paragraph line opens one, an *empty* container opener
             * does not ("-" alone has nothing to continue lazily). */
            line_info_t k = block_classify_line(ctx, input, len, j, le);
            if (k.kind == LK_PARA)
                g->nest_open = 1;
            else if (k.kind == LK_UL || k.kind == LK_OL || k.kind == LK_BQ)
                g->nest_open = (uint8_t)block_open_has_para(ctx, env, input,
                                                            len, j, le);
            else
                g->nest_open = 0;
            i = j;
            continue;
        }
        /* Left this container's margin: the line still belongs, as a lazy
         * continuation, while the container has an open paragraph and the
         * line is paragraph text.  That is the flat rule one container down,
         * so "-" / "  > alpha" / "CST" keeps "CST" in the quote inside the
         * item exactly as it would sit at the top level.  Anything else ends
         * the container, and with it every container inside it.  The line is
         * classified after this frame's strip, which is exactly how the
         * reference implementation asks the question (`_dedent` then kappa),
         * so "    3." under ">>" is a list in the quote, not item text. */
        if (!g->nest_open
            || block_classify_line(ctx, input, len, j, le).kind != LK_PARA)
            return 0;
        /* A lazy line carries no marker of its own, so the inner frames strip
         * from the same byte. */
    }
    return 1;
}

/* See the declaration above: peel the container openers off one line.  A
 * marker with text under it holds a paragraph; an empty marker does not.  The
 * recursion consumes at least one byte per step (the marker), so it terminates
 * on the line length alone. */
static int block_open_has_para(sashidown_ctx_t *ctx, block_env_t *env,
                               const char *input, size_t len, size_t p,
                               size_t le)
{
    line_info_t k;
    (void)env;
    for (;;) {
        if (p >= le)
            return 0;
        k = block_classify_line(ctx, input, len, p, le);
        if (k.kind == LK_PARA)
            return 1;
        if (k.kind != LK_UL && k.kind != LK_OL && k.kind != LK_BQ)
            return 0;
        if (k.content_start >= k.content_end)
            return 0;
        p = k.content_start;
    }
}

static int block_item_nests(sashidown_ctx_t *ctx, block_env_t *env,
                            const char *input, size_t len,
                            size_t line_start, size_t content_start,
                            size_t le, uint8_t indent)
{
    line_info_t k;
    if (env->nest_depth >= MAX_NEST_DEPTH || content_start >= le)
        return 0;
    k = block_classify_line(ctx, input, len, content_start, le);
    /* A fence and a math block are multi-line, so they nest too: the frame's
     * run end is what closes them, which is why "- ```" is a code block in the
     * item rather than three literal backticks. */
    if (k.kind != LK_UL && k.kind != LK_OL && k.kind != LK_BQ
        && k.kind != LK_FENCE && k.kind != LK_LATEX_BLOCK)
        return 0;
    block_nest_push_first(env, indent, 0, 0, line_start, content_start);
    return 1;
}

static void block_close_lists(block_env_t *env, sashidown_ctx_t *ctx);
static void block_close_all(block_env_t *env, sashidown_ctx_t *ctx,
                            sashidown_render_state_t *state);

/* Walk forward from `pos` while the innermost frame still owns the line.  A
 * blank line is owned by every container (it ends a paragraph, not the
 * container) and a line that leaves the margin is owned only while the
 * container's paragraph is open, which is the rule block_nest_holds applies
 * one line at a time.  Multi-line blocks use this to stop at the container's
 * end instead of running past it. */
static size_t block_nest_run_end(sashidown_ctx_t *ctx, block_env_t *env,
                                 const char *input, size_t len, size_t pos)
{
    size_t last = pos, d;
    /* The probe writes the frames' open-paragraph bits, so it runs on a copy:
     * asking "where does this container end" must not change the state the
     * main loop later reads. */
    block_env_t probe = *env;

    while (pos < len) {
        size_t le = block_line_end(ctx, input, len, pos);
        if (block_text_end(input, pos, le) == pos) {
            /* A blank line belongs to every container, so it is part of the
             * run too: inside a fence it is a blank code line, and the run
             * keeps it so the code block does not end one line early.  It ends
             * the containers' paragraphs, exactly as it does one line at a
             * time, so a later unindented line is not a lazy continuation of
             * the text before the blank ("- x" / "  y" / "" / "z" keeps "z"
             * outside). */
            for (d = 0; d < probe.nest_depth; d++)
                probe.nest[d].nest_open = 0;
            last = pos = block_skip_line(ctx, input, len, pos);
            continue;
        }
        if (!block_nest_holds(ctx, &probe, input, len, pos, le))
            break;
        last = pos = block_skip_line(ctx, input, len, pos);
    }
    return last;
}

/* Close the nested document's blocks and restore the outer registers. */
static void block_nest_pop(block_env_t *env, sashidown_ctx_t *ctx,
                           sashidown_render_state_t *state)
{
    struct block_nest *f;
    if (!env->nest_depth)
        return;
    /* A multi-line block the frame opened cannot outlive it: its closing tags
     * go out before the container's own, or the emission stops being a prefix
     * of the batch output ("* $$x" then a line that leaves the margin closes
     * the formula's "</p>" before the item's "</li>").  The renderers close
     * these at the end of the frame's run; this is the net for the paths that
     * reach the pop first. */
    if (state->in_table)
        table_close(state, ctx);
    if (state->in_fence) {
        fsm_append_lit(ctx, "</code></pre>\n");
        state->in_fence = 0;
    }
    if (state->in_latex_block) {
        fsm_append_lit(ctx, "$$</p>\n");
        state->in_latex_block = 0;
    }
    block_close_all(env, ctx, state);
    env->nest_depth--;
    f = &env->nest[env->nest_depth];
    /* A nested quote that needed a wrapper closes it as the frame ends: the
     * wrapper belongs to the quote run, not to the document around it, so
     * "> > a" then "b" is one nested quote and one top-level paragraph. */
    if (f->nest_wrap)
        fsm_append_lit(ctx, "</blockquote>\n");
    /* An HTML block cannot outlive the container it was opened in: the raw
     * lines were part of the nested document, so the block ends with the
     * frame instead of swallowing the lines after it ("- $$x$$<div>" then
     * "1." is a block inside the item and a list outside). */
    env->html_block = 0;
    env->ul = f->ul;
    env->ol = f->ol;
    env->bq = f->bq;
    env->para = f->para;
    env->li_open = f->li_open;
    env->li_tight = f->li_tight;
    env->li_hard_break = f->li_hard_break;
    env->li_has_text = f->li_has_text;
    env->li_indent = f->li_indent;
    env->bq_para = f->bq_para;
    env->bq_lazy = f->bq_lazy;
    env->bq_hard_break = f->bq_hard_break;
    env->ol_delim = f->ol_delim;
    env->ul_marker = f->ul_marker;
    env->nest_abs = env->nest_depth ? env->nest[env->nest_depth - 1].nest_cols
                                    : 0;
    /* The nested container interrupted the item's paragraph, so the item has
     * no text to continue lazily any more: the next unindented line starts a
     * new block rather than joining the item ("- a" / "  - b" / "c"). */
    if (env->li_open) {
        env->li_has_text = 0;
        env->li_hard_break = 0;
    }
}

static int block_line_is_blank(const char *input, size_t len, size_t pos, size_t le)
{
    (void)len;
    return pos == le || (pos + 1 == le && input[pos] == '\r');
}

/* A single blank line keeps an open list alive iff the very next line is a
 * list item. One line of lookahead only, so batch and stream agree and the
 * pending suffix stays within two lines.
 * Returns 1 = continue, 0 = close, -1 = defer (next line incomplete). */
static int block_blank_continues_list(sashidown_ctx_t *ctx, const char *input, size_t len,
                                      size_t next, size_t limit, int is_final,
                                      const block_env_t *env)
{
    if (next >= len)
        return is_final ? 0 : -1;
    if (!is_final && next >= limit)
        return -1;
    size_t le = block_line_end(ctx, input, len, next);
    if (!is_final && (le >= limit || le >= len))
        return -1;
    if (block_line_is_blank(input, len, next, le))
        return 0;
    /* The marker is read from the frame's margin, like every other classifier
     * in the loop: inside an item, "    - b" after a blank line is a sibling
     * of "  - a", which is only visible once the item's padding is stripped. */
    size_t np = env ? block_nest_pos(env, input, len, next) : next;
    line_info_t nli = block_classify_line(ctx, input, len, np, le);
    return nli.kind == LK_UL || nli.kind == LK_OL;
}

static void block_close_li(block_env_t *env, sashidown_ctx_t *ctx)
{
    if (env->li_open) {
        /* A backslash at the end of the item had no line to break to, so it
         * is literal text, not a break. */
        if (env->li_hard_break == 2)
            fsm_append_lit(ctx, "\\");
        fsm_append_lit(ctx, "</li>\n");
        env->li_open = 0;
        env->li_tight = 0;
        env->li_has_text = 0;
        env->li_hard_break = 0;
    }
}

/* Where a line's text ends for rendering: block_text_end, less a backslash
 * that is making a hard break.  That byte is consumed by the break only if a
 * line follows, so it is left to the close path, which emits it literally when
 * none does. */
static size_t block_render_end(const char *input, size_t start, size_t le)
{
    size_t end = block_text_end(input, start, le);
    if (end > start && input[end - 1] == '\\'
        && block_line_hard_bs(input, end, le))
        end--;
    return end;
}

/* Content column of an item marker: its indent plus the marker's own width, so
 * that "- " is 2 and "1. " is 3.  A following marker at or past this column is
 * item content (it would nest); one to its left is a sibling.
 *
 * An empty item ("-" or "1." alone, trailing blanks allowed) has no content
 * start to measure, but CommonMark still assigns it the column marker + one
 * space: that is what decides whether the next line belongs to the item
 * ("-" then "  foo") or starts a new block ("-" then " foo"). */
static uint8_t block_item_cols(const char *input, size_t pos, size_t le,
                               size_t content_start)
{
    size_t first = pos;
    size_t indent = block_indent_cols(input, pos, le, &first);
    if (content_start >= le) {
        size_t w = 1; /* the bullet */
        if (first < le && input[first] >= '0' && input[first] <= '9') {
            w = 0;
            while (first + w < le && input[first + w] >= '0'
                   && input[first + w] <= '9')
                w++;
            w++; /* the '.' or ')' */
        }
        size_t col = indent + w + 1;
        return (uint8_t)(col > 255 ? 255 : col);
    }
    if (content_start < first)
        content_start = first;
    size_t col = indent + (content_start - first);
    return (uint8_t)(col > 255 ? 255 : col);
}

/* Close the open block containers in the order that keeps the tags well
 * formed: an inner list closes before the quote it sits in, and its last
 * <li> closes before the list. */
static void block_close_lists(block_env_t *env, sashidown_ctx_t *ctx)
{
    block_close_li(env, ctx);
    if (env->ul) {
        fsm_append_lit(ctx, "</ul>\n");
        env->ul = 0;
    }
    if (env->ol) {
        fsm_append_lit(ctx, "</ol>\n");
        env->ol = 0;
    }
    /* A list opened inside a quote closes with a </blockquote> after it, which
     * the caller emits; the quote flag stays set, so the caller knows. */
}

static void block_close_para(block_env_t *env, sashidown_ctx_t *ctx,
                             sashidown_render_state_t *rs)
{
    if (env->para) {
        inline_state_t ist;
        inline_load_from_state(rs, &ist);
        inline_flush_open(ctx, &ist);
        /* A backslash at the end of the paragraph had no line to break to, so
         * it is literal text, not a break. */
        if (rs->para_hard_break == 2)
            fsm_append_lit(ctx, "\\");
        fsm_append_lit(ctx, "</p>\n");
        env->para = 0;
        inline_reset(&ist);
        inline_store_to_state(rs, &ist);
    }
}

/* Close the paragraph open inside a quote: open spans first, then a backslash
 * that was making a hard break no line followed, then the paragraph.  Every
 * path that leaves a quote paragraph goes through here, so each byte goes out
 * exactly once.  The order is the one block_close_para uses for a plain
 * paragraph, so the two agree byte for byte. */
static void block_close_bq_para(block_env_t *env, sashidown_ctx_t *ctx,
                                sashidown_render_state_t *rs)
{
    inline_state_t ist;
    if (!env->bq_para)
        return;
    inline_load_bq_state(rs, &ist);
    inline_flush_open(ctx, &ist);
    if (env->bq_hard_break == 2)
        fsm_append_lit(ctx, "\\");
    fsm_append_lit(ctx, "</p>\n");
    env->bq_para = 0;
    env->bq_hard_break = 0;
    inline_reset(&ist);
    inline_store_bq_state(rs, &ist);
}

static void block_close_all(block_env_t *env, sashidown_ctx_t *ctx,
                            sashidown_render_state_t *rs)
{
    env->bq_lazy = 0;
    if (!env->ul && !env->ol && !env->para && !env->bq) return;
    block_close_lists(env, ctx);
    block_close_para(env, ctx, rs);
    if (env->bq) {
        /* A quote paragraph is closed before the quote itself. */
        block_close_bq_para(env, ctx, rs);
        fsm_append_lit(ctx, "</blockquote>\n");
        env->bq = 0;
    }
}

static void table_close(sashidown_render_state_t *state, sashidown_ctx_t *ctx)
{
    if (!state->in_table)
        return;
    fsm_append_lit(ctx, "</tbody>\n</table>\n");
    state->in_table = 0;
    state->table_cols = 0;
}

void sashidown_render_state_init(sashidown_render_state_t *state)
{
    if (state)
        memset(state, 0, sizeof(*state));
}

/* Continue an open table: emit body rows until a terminator line (left unconsumed)
 * or soft-stop. Returns 1 if still in_table waiting for more input. */
static int render_table_body_continue(sashidown_ctx_t *ctx,
                                      sashidown_render_state_t *state,
                                      const char *input, size_t len,
                                      size_t *pos_io, size_t stop, int is_final)
{
    size_t pos = *pos_io;
    size_t limit = is_final ? len : stop;
    int cols = state->table_cols;

    while (pos < limit) {
        size_t le = block_line_end(ctx, input, len, pos);
        int empty = (pos == le || (pos + 1 == le && input[pos] == '\r'));
        if (empty) {
            table_close(state, ctx);
            *pos_io = pos;
            return 0;
        }

        size_t llen = le - pos;
        if (!memchr(input + pos, '|', llen) ||
            table_is_separator_row(input + pos, llen)) {
            table_close(state, ctx);
            *pos_io = pos;
            return 0;
        }

        /* Line must lie fully inside the soft window (newline included). */
        if (!is_final) {
            int complete = (le < len && input[le] == '\n' && le + 1 <= stop);
            if (!complete) {
                *pos_io = pos;
                return 1;
            }
        }

        render_table_row_at(ctx, input, len, pos, le, cols, 0);
        pos = block_skip_line(ctx, input, len, pos);
        if (ctx->overflow) {
            *pos_io = pos;
            return 1;
        }
    }

    *pos_io = pos;
    if (is_final) {
        table_close(state, ctx);
        return 0;
    }
    return state->in_table ? 1 : 0;
}

/* Try to open a table at pos (line has '|'). 
 * Returns 1 if opened (pos_out after sep), 0 if not a table,
 * -1 if need more input (defer, pos unchanged). */
static int try_open_table(sashidown_ctx_t *ctx, sashidown_render_state_t *state,
                          block_env_t *env, const char *input, size_t len,
                          size_t pos, size_t le, size_t stop, int is_final,
                          size_t *pos_out)
{
    int has_pipe = 0;
    int cols = table_count_cols(input + pos, le - pos, &has_pipe);
    if (!has_pipe)
        return 0;

    if (le >= len || input[le] != '\n')
        return is_final ? 0 : -1;

    size_t next = le + 1;
    if (next >= len)
        return is_final ? 0 : -1;
    if (!is_final && next >= stop)
        return -1;

    size_t nle = block_line_end(ctx, input, len, next);
    if (!table_is_separator_row(input + next, nle - next)) {
        block_line_seek(ctx, pos);
        return 0;
    }

    if (!is_final && nle >= stop && (nle >= len || input[nle] != '\n')) {
        block_line_seek(ctx, pos);
        return -1;
    }

    block_close_all(env, ctx, state);
    state->pending_valid = 0;
    state->para_hard_break = 0;

    fsm_append_lit(ctx, "<table>\n<thead>\n");
    render_table_row_at(ctx, input, len, pos, le, cols, 1);
    fsm_append_lit(ctx, "</thead>\n<tbody>\n");
    if (ctx->overflow) {
        /* Partial tags may be in the attempt buffer; stream rewinds state.
         * Do not commit in_table or advance pos. */
        block_line_seek(ctx, pos);
        *pos_out = pos;
        return 1;
    }

    state->in_table = 1;
    state->table_cols = cols;
    *pos_out = block_skip_line(ctx, input, len, next);
    return 1;
}

int sashidown_render_incremental(
    sashidown_ctx_t *restrict ctx,
    sashidown_render_state_t *restrict state,
    const char *restrict input, size_t len,
    size_t *pos_io,
    size_t stop,
    int is_final)
{
    size_t pos = *pos_io;
    block_env_t *env = &state->block;

    if (state->in_fence) {
        render_codeblock(ctx, input, len, &pos, env, NULL, stop, is_final, state);
        *pos_io = pos;
        if (ctx->overflow)
            return -1;
        if (state->in_fence && !is_final && pos >= stop)
            return 0;
    }

    if (state->in_latex_block) {
        render_latex_block_multiline(ctx, input, len, &pos, env, stop, is_final,
                                     state);
        *pos_io = pos;
        if (ctx->overflow)
            return -1;
        if (state->in_latex_block && !is_final && pos >= stop)
            return 0;
    }

    if (state->in_table) {
        int waiting = render_table_body_continue(ctx, state, input, len,
                                                 &pos, stop, is_final);
        *pos_io = pos;
        if (ctx->overflow)
            return -1;
        if (waiting)
            return 0;
        /* Terminator line left at pos — fall through to normal dispatch. */
    }

    size_t limit = is_final ? len : stop;

    while (pos < limit) {
        size_t le = 0;
        line_info_t li;
        int have_li = 0;
        /* Line start inside the innermost open frame.  Equal to `pos` at the
         * top level, so nothing below changes there; inside a frame it is
         * `pos` shifted past the frame's margin, which is the whole of what
         * nesting needs -- the classifiers see the line the nested document
         * would have, and every slice they return is already absolute. */
        /* The nested document's cursor on this line: a fresh line starts at
         * its first byte, a line the loop re-entered mid-way starts where the
         * previous block stopped. */
        if (pos == 0 || input[pos - 1] == '\n')
            env->nest_cur = 0;
        else if (env->nest_cur < pos)
            env->nest_cur = pos;
        size_t lp = block_nest_pos(env, input, len, pos);

        /* An open HTML block absorbs every line until its end condition: the
         * text is raw, so nothing on it is a block opener.  This is the same
         * shape as the fence loop, and it is one line of state -- the type --
         * so the pending window stays within a line.
         *
         * For types 6 and 7 the end condition *is* the blank line, and a blank
         * line belongs to no block: it closes this one and is not emitted. */
        if (env->html_block) {
            le = block_line_end(ctx, input, len, pos);
            /* An HTML block opened inside a container ends with the
             * container's run: a line that leaves the margin is not raw text
             * of the block, it is the end of the nested document. */
            if (env->nest_depth
                && !block_nest_holds(ctx, env, input, len, pos, le)) {
                block_nest_pop(env, ctx, state);
                continue;
            }
            if (env->html_block >= 6
                && block_html_end(env->html_block, input + pos, le - pos)) {
                env->html_block = 0;
                pos = block_skip_line(ctx, input, len, pos);
                continue;
            }
            render_html_line(ctx, input, pos, le);
            if (block_html_end(env->html_block, input + pos, le - pos))
                env->html_block = 0;
            pos = block_skip_line(ctx, input, len, pos);
            continue;
        }

        if (state->pending_valid && state->pending_pos == pos) {
            li = state->pending_li;
            le = state->pending_le;
            state->pending_valid = 0;
            have_li = 1;
        }

        /* A line that leaves the innermost frame ends it: close the nested
         * document's blocks, restore the outer registers, and re-run the same
         * line in the outer frame.  Nothing is retracted -- the frame's bytes
         * are already out -- so this is still confirmation-faithful. */
        if (env->nest_depth) {
            size_t nle = have_li ? le : block_line_end(ctx, input, len, pos);
            if (!block_nest_holds(ctx, env, input, len, pos, nle)) {
                block_nest_pop(env, ctx, state);
                continue;
            }
        }

        /* A quote opener at the open item's margin is a quote inside the item,
         * not a quote after it: "* a" then "  > b" nests.  The test is the item
         * margin the flat path already computes, so it is one indent compare;
         * the push is the same bounded frame a nested list uses. */
        if (!have_li && env->li_open && env->li_tight
            && env->nest_depth < MAX_NEST_DEPTH) {
            size_t qs = 0;
            le = block_line_end(ctx, input, len, lp);
            if (block_indent_cols(input, lp, le, &qs) >= env->li_indent
                && block_classify_line(ctx, input, len, qs, le).kind == LK_BQ) {
                /* The quote nests even with nothing after the '>': "-" then
                 * "  >" is an item holding an empty quote, not a quote after
                 * the list, because the marker sits at the item's margin. */
                if (env->li_has_text) {
                    if (env->li_hard_break)
                        fsm_append_lit(ctx, "<br />\n");
                    else
                        fsm_append(ctx, '\n');
                }
                block_nest_push(env, 0, env->li_indent, 0, 0);
                continue;
            }
        }

        if (!have_li) {
            le = block_line_end(ctx, input, len, lp);
            /* Empty lines: no table/setext probes. */
            if (block_line_is_blank(input, len, lp, le)) {
                size_t after = block_skip_line(ctx, input, len, pos);
                if (env->ul || env->ol) {
                    int lc = block_blank_continues_list(ctx, input, len, after,
                                                        limit, is_final, env);
                    if (lc < 0) {
                        block_line_seek(ctx, pos);
                        break;
                    }
                    if (lc > 0) {
                        /* A blank line ended the item's paragraph, so the next
                         * marker line is a sibling item, not item content. */
                        env->li_tight = 0;
                        pos = after;
                        continue;
                    }
                }
                block_close_all(env, ctx, state);
                state->para_hard_break = 0;
                pos = after;
                continue;
            }
        }

        /* Table open (scheme C): commit on header+sep, then body streams. */
        /* A tight item continuation lives in the open item's paragraph, and a
         * GFM table cannot interrupt a paragraph: classify those lines first
         * so the continuation wins over the table probe, as it does in L0. */
        if (!have_li && env->li_open && env->li_tight) {
            line_info_t ci = block_classify_line_env(ctx, input, len, lp, le, env);
            if (ci.kind == LK_ITEM_CONT) {
                li = ci;
                have_li = 1;
            }
        }

        if (!(have_li && li.kind == LK_ITEM_CONT) && lp < le &&
            memchr(input + lp, '|', le - lp) != NULL) {
            size_t newt = 0;
            int tr = try_open_table(ctx, state, env, input, len, lp, le,
                                    stop, is_final, &newt);
            if (tr < 0)
                break;
            if (tr > 0) {
                if (ctx->overflow)
                    goto done;
                pos = newt;
                block_line_seek(ctx, pos);
                if (state->in_table) {
                    int waiting = render_table_body_continue(ctx, state, input, len,
                                                             &pos, stop, is_final);
                    if (ctx->overflow)
                        goto done;
                    if (waiting)
                        goto done;
                }
                continue;
            }
        }

        if (!have_li) {
            li = block_classify_line_quote(ctx, input, len, lp, le, env);
            have_li = 1;
        }

        /* Setext: only paragraph lines; peek next line without dirtying cursor. */
        if (li.kind == LK_PARA) {
            line_info_t sli;
            size_t send = 0;
            /* The underline is read from the frame's margin, so a setext
             * heading inside an item is the heading the nested document would
             * have: "  bar__" / "    -" is <h2>, not a paragraph and a bullet.
             * The underline must also still be inside the container's run: a
             * "-" at the left margin is a sibling list, not an underline. */
            size_t snext = 0;
            int sr = 0;
            if (env->nest_depth) {
                if (!is_final && le + 1 >= stop) {
                    /* The line after this one is still incomplete, so whether
                     * it underlines this line is not decided: hold the line
                     * instead of emitting it as a paragraph, exactly as the
                     * flat path's block_try_setext defers ("3. x" then a
                     * "---" that has not arrived yet is a heading). */
                    sr = -1;
                } else if (le < len && input[le] == '\n'
                    && block_nest_run_end(ctx, env, input, len, le + 1)
                           > le + 1) {
                    snext = block_nest_pos(env, input, len, le + 1);
                    sr = block_try_setext_nested(ctx, input, len, lp, le, snext,
                                                 stop, is_final, &sli, &send);
                }
                /* A line outside the run is a sibling list marker, not an
                 * underline: nesting must not turn "- a / bar__ / -" into a
                 * heading that the flat reading would not make. */
            } else {
                sr = block_try_setext(ctx, input, len, lp, le, stop, is_final,
                                      &sli, &send);
            }
            if (sr < 0)
                break;
            if (sr > 0) {
                block_close_all(env, ctx, state);
                state->pending_valid = 0;
                state->para_hard_break = 0;
                {
                    int lvl = sli.heading_level;
                    switch (lvl) {
                    case 1: fsm_append_lit(ctx, "<h1>"); break;
                    case 2: fsm_append_lit(ctx, "<h2>"); break;
                    case 3: fsm_append_lit(ctx, "<h3>"); break;
                    case 4: fsm_append_lit(ctx, "<h4>"); break;
                    case 5: fsm_append_lit(ctx, "<h5>"); break;
                    default: fsm_append_lit(ctx, "<h6>"); break;
                    }
                    {
                        inline_state_t ist = {0, 0, 0, 0, 0, 0};
                        render_inline_range(ctx, input, len, sli.content_start,
                                           sli.content_end, 1, &ist, 1);
                    }
                    switch (lvl) {
                    case 1: fsm_append_lit(ctx, "</h1>\n"); break;
                    case 2: fsm_append_lit(ctx, "</h2>\n"); break;
                    case 3: fsm_append_lit(ctx, "</h3>\n"); break;
                    case 4: fsm_append_lit(ctx, "</h4>\n"); break;
                    case 5: fsm_append_lit(ctx, "</h5>\n"); break;
                    default: fsm_append_lit(ctx, "</h6>\n"); break;
                    }
                }
                pos = send;
                block_line_seek(ctx, pos);
                continue;
            }
        }

        switch (li.kind) {
        case LK_EMPTY: {
            size_t after = block_skip_line(ctx, input, len, pos);
            if (env->ul || env->ol) {
                int lc = block_blank_continues_list(ctx, input, len, after,
                                                    limit, is_final, env);
                if (lc < 0) {
                    state->pending_valid = 1;
                    state->pending_pos = pos;
                    state->pending_le = le;
                    state->pending_li = li;
                    block_line_seek(ctx, pos);
                    goto done;
                }
                if (lc > 0) {
                    /* The list continues, so the open item stays open: a
                     * following LK_ITEM_CONT line belongs inside it.  The
                     * blank line did end the item's paragraph, though, so a
                     * marker line that kappa reads as text is no longer a
                     * continuation of it. */
                    env->li_tight = 0;
                    pos = after;
                    break;
                }
            }
            /* A blank line ends the item.  Close </li> before the list so the
             * tag order stays well formed. */
            block_close_li(env, ctx);
            block_close_all(env, ctx, state);
            state->para_hard_break = 0;
            pos = after;
            break;
        }

        case LK_HR:
            block_close_all(env, ctx, state);
            state->para_hard_break = 0;
            fsm_append_lit(ctx, "<hr />\n");
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_HTML_BLOCK:
            /* The line and every following line up to the type's end condition
             * are raw HTML: copied, not escaped, and no inline rule applies.
             * Types 1..6 may interrupt a paragraph, type 7 may not -- the
             * classifier already turned that case back into LK_PARA. */
            block_close_all(env, ctx, state);
            state->para_hard_break = 0;
            render_html_line(ctx, input, lp, le);
            env->html_block = 0;
            if (!block_html_end(li.html_type, input + lp, le - lp))
                env->html_block = (uint8_t)li.html_type;
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_FENCE: {
            block_close_all(env, ctx, state);
            state->para_hard_break = 0;
            render_codeblock(ctx, input, len, &pos, env, &li, stop, is_final,
                             state);
            if (state->in_fence && !is_final && pos >= stop)
                goto done;
            break;
        }

        case LK_LATEX_LINE:
            block_close_all(env, ctx, state);
            state->para_hard_break = 0;
            fsm_append_lit(ctx, "<p>$$");
            html_escape(ctx, input + li.content_start,
                        li.content_end - li.content_start);
            fsm_append_lit(ctx, "$$</p>\n");
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_LATEX_BLOCK:
            block_close_all(env, ctx, state);
            state->para_hard_break = 0;
            render_latex_block_multiline(ctx, input, len, &pos, env, stop,
                                         is_final, state);
            if (state->in_latex_block && !is_final && pos >= stop)
                goto done;
            break;

        case LK_HEADING:
            block_close_all(env, ctx, state);
            state->para_hard_break = 0;
            {
                int lvl = li.heading_level;
                size_t hend = li.content_end;
                switch (lvl) {
                case 1: fsm_append_lit(ctx, "<h1>"); break;
                case 2: fsm_append_lit(ctx, "<h2>"); break;
                case 3: fsm_append_lit(ctx, "<h3>"); break;
                case 4: fsm_append_lit(ctx, "<h4>"); break;
                case 5: fsm_append_lit(ctx, "<h5>"); break;
                default: fsm_append_lit(ctx, "<h6>"); break;
                }
                {
                    inline_state_t ist = {0, 0, 0, 0, 0, 0};
                    render_inline_range(ctx, input, len, li.content_start, hend, 1, &ist, 1);
                }
                switch (lvl) {
                case 1: fsm_append_lit(ctx, "</h1>\n"); break;
                case 2: fsm_append_lit(ctx, "</h2>\n"); break;
                case 3: fsm_append_lit(ctx, "</h3>\n"); break;
                case 4: fsm_append_lit(ctx, "</h4>\n"); break;
                case 5: fsm_append_lit(ctx, "</h5>\n"); break;
                default: fsm_append_lit(ctx, "</h6>\n"); break;
                }
            }
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_BQ:
            /* A quote line whose content is itself a quote opens a nested
             * quote: "> > foo" is a quote inside a quote, not a paragraph that
             * starts with '>'.  Same bounded mechanism as a nested list --
             * push a frame at the content column and re-read the line there.
             * One line of lookahead, so the lag bound is unchanged. */
            if (!li.bq_lazy_line && env->nest_depth < MAX_NEST_DEPTH
                && li.content_end > li.content_start) {
                line_info_t dk = block_classify_line(ctx, input, len,
                                                     li.content_start, le);
                size_t dst = li.content_start, dcol = 0;
                if (block_indent_cols(input, li.content_start, le, &dst) >= 4) {
                    dst = li.content_start;
                }
                dk = block_classify_line(ctx, input, len, dst, le);
                (void)dcol;
                if (dk.kind == LK_BQ) {
                    /* The enclosing paragraph ends before the nested quote
                     * opens: "> a" then "> > b" is a paragraph and a quote,
                     * not a quote inside the paragraph. */
                    block_close_bq_para(env, ctx, state);
                    block_close_para(env, ctx, state);
                    env->bq_lazy = 0;
                    /* The wrapper, when there is no quote open outside, is the
                     * frame's own: it closes when the run ends, so "> > a"
                     * then "b" is a nested quote and one outer paragraph. */
                    int wrap = !env->bq;
                    if (wrap) {
                        block_close_lists(env, ctx);
                        fsm_append_lit(ctx, "<blockquote>\n");
                    }
                    state->para_hard_break = 0;
                    /* The frame records where its own document starts on this
                     * line, so a nested quote opened mid-line ("$$y$$>>") is
                     * read from the byte after the marker instead of from the
                     * marker again. */
                    block_nest_push(env, 0, 0, 1, wrap);
                    /* A quote opened inside a line ("$$y$$>>") consumes up to
                     * its content: the cursor is what keeps the marker from
                     * being read again on the same bytes. */
                    if (lp > 0 && input[lp - 1] != '\n'
                        && env->nest_cur < li.content_start)
                        env->nest_cur = li.content_start;
                    /* The line is re-read from the frame's margin: one '>'
                     * per recursion is exactly the strip. */
                    env->bq = 0;
                    break;
                }
            }
            if (!env->bq) {
                block_close_lists(env, ctx);
                fsm_append_lit(ctx, "<blockquote>\n");
                env->bq = 1;
            }
            state->para_hard_break = 0;
            {
                /* A quote line's content is itself a block: "> # Foo" is a
                 * heading inside the quote, "> ---" a thematic break.  These
                 * single-line openers cost no extra state -- the content is
                 * already in hand -- so they are decided here rather than
                 * letting the line fall through to paragraph text.
                 *
                 * A lazily continued line carries no '>' at all, so it is
                 * paragraph text by definition and must not be re-classified:
                 * "> foo" then "    - bar" is one paragraph. */
                line_info_t inner = li.bq_lazy_line
                                     ? li
                                     : block_classify_line(ctx, input, len,
                                                           li.content_start, le);
                /* "$$" at the content start of a quote line is not a math
                 * block: the reference classifies the line as the *source*
                 * line sees it, where the '>' is still there, so "> $$x$$ y"
                 * is paragraph text "$$x$$ y" and keeps "y" in the quote.
                 * Treating it as a block here would close the paragraph at the
                 * closing "$$" and drop the rest of the line out of the
                 * quote. */
                if (inner.kind == LK_LATEX_BLOCK)
                    inner.kind = LK_PARA;
                if (inner.kind == LK_HEADING) {
                    block_close_bq_para(env, ctx, state);
                    env->bq_lazy = 0;
                    {
                        int lvl = inner.heading_level;
                        switch (lvl) {
                        case 1: fsm_append_lit(ctx, "<h1>"); break;
                        case 2: fsm_append_lit(ctx, "<h2>"); break;
                        case 3: fsm_append_lit(ctx, "<h3>"); break;
                        case 4: fsm_append_lit(ctx, "<h4>"); break;
                        case 5: fsm_append_lit(ctx, "<h5>"); break;
                        default: fsm_append_lit(ctx, "<h6>"); break;
                        }
                        inline_state_t ist = {0, 0, 0, 0, 0, 0};
                        render_inline_range(ctx, input, len, inner.content_start,
                                            inner.content_end, 1, &ist, 1);
                        switch (lvl) {
                        case 1: fsm_append_lit(ctx, "</h1>\n"); break;
                        case 2: fsm_append_lit(ctx, "</h2>\n"); break;
                        case 3: fsm_append_lit(ctx, "</h3>\n"); break;
                        case 4: fsm_append_lit(ctx, "</h4>\n"); break;
                        case 5: fsm_append_lit(ctx, "</h5>\n"); break;
                        default: fsm_append_lit(ctx, "</h6>\n"); break;
                        }
                    }
                    pos = block_skip_line(ctx, input, len, pos);
                    break;
                }
                if (inner.kind == LK_HR) {
                    block_close_bq_para(env, ctx, state);
                    env->bq_lazy = 0;
                    fsm_append_lit(ctx, "<hr />\n");
                    pos = block_skip_line(ctx, input, len, pos);
                    break;
                }
                if (inner.kind == LK_FENCE
                    || inner.kind == LK_LATEX_BLOCK) {
                    /* "> ```" opens a code block inside the quote, not a
                     * paragraph of inline code: the fence spans lines, so the
                     * quote frame owns it and render_codeblock's run end --
                     * the same predicate the frame's own line loop uses -- is
                     * what closes it.  The quote is already open here, so the
                     * frame carries no wrapper of its own. */
                    /* Depth exhausted, or the frame cannot make progress: fall
                     * through and let the line be the quote's paragraph text.
                     * Re-reading it here would loop -- a mid-line position is
                     * not stripped by the frames, so the same '>' would open
                     * the same frame again. */
                    if (env->nest_depth < MAX_NEST_DEPTH) {
                        block_close_bq_para(env, ctx, state);
                        block_close_para(env, ctx, state);
                        env->bq_lazy = 0;
                        state->para_hard_break = 0;
                        block_nest_push(env, 0, 0, 1, 0);
                        /* A quote opened inside a line ("$$y$$>```") consumes
                         * up to its content: the cursor is what keeps the '>'
                         * from being read again. */
                        if (pos > 0 && input[pos - 1] != '\n'
                            && env->nest_cur < inner.content_start)
                            env->nest_cur = inner.content_start;
                        /* The line is re-read from the frame's margin, where
                         * the '>' has been stripped and the fence is a
                         * fence. */
                        env->bq = 0;
                        break;
                    }
                }
                if (inner.kind == LK_UL || inner.kind == LK_OL) {
                    /* A list marker inside the quote: "> - foo" opens a list in
                     * the quote, not a paragraph line that happens to start
                     * with a dash.  The list is closed by the next quote line
                     * that is not a marker, or by the quote itself. */
                    block_close_bq_para(env, ctx, state);
                    env->bq_lazy = 0;
                    if (inner.kind == LK_UL) {
                        if (env->ol) {
                            block_close_li(env, ctx);
                            fsm_append_lit(ctx, "</ol>\n");
                            env->ol = 0;
                        }
                        if (env->ul && env->ul_marker && inner.ul_marker
                            && env->ul_marker != inner.ul_marker) {
                            block_close_li(env, ctx);
                            fsm_append_lit(ctx, "</ul>\n");
                            env->ul = 0;
                        }
                        if (!env->ul) {
                            fsm_append_lit(ctx, "<ul>\n");
                            env->ul = 1;
                        }
                        env->ul_marker = inner.ul_marker;
                    } else {
                        if (env->ul) {
                            block_close_li(env, ctx);
                            fsm_append_lit(ctx, "</ul>\n");
                            env->ul = 0;
                        }
                        if (!env->ol) {
                            fsm_append_lit(ctx, "<ol>\n");
                            env->ol = 1;
                        }
                        env->ol_delim = inner.ol_delim;
                    }
                    block_close_li(env, ctx);
                    fsm_append_lit(ctx, "<li>");
                    env->li_open = 1;
                    env->li_tight = 1;
                    env->li_indent = block_item_cols(input, li.content_start, le,
                                                     inner.content_start);
                    {
                        inline_state_t ist = {0, 0, 0, 0, 0, 0};
                        render_inline_range(ctx, input, len, inner.content_start,
                                            block_render_end(input, inner.content_start, le),
                                            1, &ist, 1);
                    }
                    /* The item line may itself end with a hard break, which
                     * the next line of the item proves real -- and, for the
                     * backslash form, the close path puts back if none does. */
                    env->li_hard_break
                        = (uint8_t)(block_line_hard_break(input,
                                                          block_text_end(input,
                                                                         inner.content_start,
                                                                         le),
                                                          le)
                                    ? (block_line_hard_bs(input,
                                                          block_text_end(input,
                                                                         inner.content_start,
                                                                         le),
                                                          le) ? 2 : 1)
                                    : 0);
                    env->li_has_text
                        = (uint8_t)(block_text_end(input, inner.content_start, le)
                                    > inner.content_start);
                    pos = block_skip_line(ctx, input, len, pos);
                    break;
                }
            }
            {
                size_t cend = block_text_end(input, li.content_start, le);
                if (cend == li.content_start) {
                    /* ">" with nothing after it is an empty quote line: it
                     * separates paragraphs inside the quote, so it closes the
                     * open one instead of emitting an empty <p></p>. */
                    block_close_bq_para(env, ctx, state);
                    block_close_lists(env, ctx);
                    env->bq_lazy = 0;
                    pos = block_skip_line(ctx, input, len, pos);
                    break;
                }
                /* A quote line that is not a list marker ends any list opened
                 * inside the quote. */
                block_close_lists(env, ctx);
                int bhard = block_line_hard_break(input, cend, le)
                            ? (block_line_hard_bs(input, cend, le) ? 2 : 1)
                            : 0;
                if (!env->bq_para) {
                    fsm_append_lit(ctx, "<p>");
                    env->bq_para = 1;
                } else if (env->bq_hard_break) {
                    /* The previous quote line ended with a hard break and this
                     * line continues the same paragraph, so the break is real.
                     * Emitting it one line late is what lets a break at the
                     * end of the quote be dropped -- one line of lookahead. */
                    fsm_append_lit(ctx, "<br />\n");
                } else {
                    fsm_append(ctx, '\n');
                }
                env->bq_hard_break = (uint8_t)bhard;
                /* This line was paragraph text inside the quote, so one more
                 * unmarked paragraph line may continue it (lazy). */
                env->bq_lazy = 1;
                {
                    /* A span opened on this line stays open for the next one:
                     * the quote paragraph spans lines exactly as a plain
                     * paragraph does, so the five bits live in the state and
                     * the run is rendered without flushing. */
                    inline_state_t ist;
                    inline_load_bq_state(state, &ist);
                    render_inline_range(ctx, input, len, li.content_start,
                                        block_render_end(input, li.content_start, le),
                                        1, &ist, 0);
                    inline_store_bq_state(state, &ist);
                }
            }
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_UL:
            /* A list left inside a quote closes first and the quote after it,
             * so the tags nest the way the blocks do.  A sibling item of an
             * open <ul> is not a close at all: only the <li> ends here. */
            env->bq_lazy = 0;
            if (env->bq) {
                block_close_lists(env, ctx);
                block_close_bq_para(env, ctx, state);
                fsm_append_lit(ctx, "</blockquote>\n");
                env->bq = 0;
            }
            if (env->ol) {
                block_close_li(env, ctx);
                fsm_append_lit(ctx, "</ol>\n");
                env->ol = 0;
            }
            /* A bullet that changes character starts a new list: CommonMark's
             * marker-change rule, the same one the ordered delimiter follows. */
            if (env->ul && env->ul_marker && li.ul_marker
                && env->ul_marker != li.ul_marker) {
                block_close_li(env, ctx);
                fsm_append_lit(ctx, "</ul>\n");
                env->ul = 0;
            }
            if (!env->ul) {
                fsm_append_lit(ctx, "<ul>\n");
                env->ul = 1;
            }
            env->ul_marker = li.ul_marker;
            block_close_li(env, ctx);
            state->para_hard_break = 0;
            fsm_append_lit(ctx, "<li>");
            env->li_open = 1;
            env->li_tight = 1;
            env->li_indent = block_item_cols(input, lp, le, li.content_start);
            if (li.task == 1)
                fsm_append_lit(ctx, "<input type=\"checkbox\" disabled=\"\" /> ");
            else if (li.task == 2)
                fsm_append_lit(ctx, "<input type=\"checkbox\" disabled=\"\" checked=\"\" /> ");
            /* "- - foo" is an item holding a list, "- > foo" a quote, and
             * "- ```" a code block: the item's content is a document, read
             * again from the item's margin by the same bounded frame. */
            if (block_item_nests(ctx, env, input, len, lp, li.content_start,
                                 le, env->li_indent))
                break;
            {
                inline_state_t ist = {0, 0, 0, 0, 0, 0};
                render_inline_range(ctx, input, len, li.content_start,
                                    block_render_end(input, li.content_start, le),
                                    1, &ist, 1);
            }
            env->li_hard_break
                = (uint8_t)(block_line_hard_break(input,
                                                 block_text_end(input,
                                                                li.content_start, le),
                                                 le)
                            ? (block_line_hard_bs(input,
                                                  block_text_end(input,
                                                                 li.content_start, le),
                                                  le) ? 2 : 1)
                            : 0);
            env->li_has_text
                = (uint8_t)(block_text_end(input, li.content_start, le)
                            > li.content_start);
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_ITEM_CONT:
            /* A line continuing an open list item whose first byte happens to
             * be the marker character. The item is still open, so render the
             * line inline (a newline separates it from the previous line,
             * exactly as for a paragraph continuation) instead of closing the
             * list and opening a new one. */
            state->para_hard_break = 0;

            /* A marker indented to the item's content column is a nested
             * container, not item text.  The decision is one indent compare
             * against `li_indent`, both already in the state, so it stays
             * inside T; the nested lines are then read from the frame's
             * margin and the same loop renders them.  The depth bound is what
             * keeps the state finite.
             *
             * This covers a nested list and, with the same test, any opener
             * that is not a paragraph line -- "  > b" opens a quote inside the
             * item.  Only a *paragraph*-class line at the margin is item text,
             * because that is the lazy continuation the flat path models. */
            if (env->nest_depth < MAX_NEST_DEPTH) {
                size_t ns = 0;
                size_t nindent = block_indent_cols(input, lp, le, &ns);
                if (nindent >= env->li_indent) {
                    size_t dstart
                        = block_dedent_start(input, len, lp, env->li_indent);
                    line_info_t dk = block_classify_line(ctx, input, len, dstart,
                                                         le);
                    if (dk.kind == LK_UL || dk.kind == LK_OL
                        || dk.kind == LK_BQ) {
                        if (env->li_has_text) {
                            if (env->li_hard_break)
                                fsm_append_lit(ctx, "<br />\n");
                            else
                                fsm_append(ctx, '\n');
                        }
                        block_nest_push(env, 0, env->li_indent, 0, 0);
                        /* The opener line opens the nested container itself,
                         * so it is classified again from the frame's margin. */
                        break;
                    }
                }
            }

            env->li_tight = 1;
            /* An empty item ("-" alone) has no text yet, so the first
             * continuation is its content and must not be preceded by a
             * newline: "-" then "  foo" is "<li>foo</li>", not "<li>\nfoo".
             * Otherwise this line is separated from the previous one by a soft
             * break -- or by the hard break the previous line ended with, which
             * the next line proves real. */
            if (env->li_has_text) {
                if (env->li_hard_break)
                    fsm_append_lit(ctx, "<br />\n");
                else
                    fsm_append(ctx, '\n');
            }
            {
                inline_state_t ist = {0, 0, 0, 0, 0, 0};
                render_inline_range(ctx, input, len, li.content_start,
                                    block_render_end(input, li.content_start, le),
                                    1, &ist, 1);
            }
            env->li_hard_break
                = (uint8_t)(block_line_hard_break(input,
                                                 block_text_end(input,
                                                                li.content_start, le),
                                                 le)
                            ? (block_line_hard_bs(input,
                                                  block_text_end(input,
                                                                 li.content_start, le),
                                                  le) ? 2 : 1)
                            : 0);
            env->li_has_text = (uint8_t)(block_text_end(input, li.content_start, le)
                                         > li.content_start);
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_OL:
            /* Same nesting order as LK_UL: an inner list closes before the
             * quote it sits in, and the last <li> before its list. */
            env->bq_lazy = 0;
            if (env->bq) {
                block_close_lists(env, ctx);
                block_close_bq_para(env, ctx, state);
                fsm_append_lit(ctx, "</blockquote>\n");
                env->bq = 0;
            }
            if (env->ul) {
                block_close_li(env, ctx);
                fsm_append_lit(ctx, "</ul>\n");
                env->ul = 0;
            }
            /* A different delimiter starts a new list: "1. a" then "2) b" is
             * two lists in CommonMark, because the marker style changed. */
            if (env->ol && env->ol_delim && li.ol_delim
                && env->ol_delim != li.ol_delim) {
                block_close_li(env, ctx);
                fsm_append_lit(ctx, "</ol>\n");
                env->ol = 0;
            }
            if (!env->ol) {
                if (li.ol_num != 1) {
                    char obuf[32];
                    int on = snprintf(obuf, sizeof(obuf), "<ol start=\"%d\">\n",
                                      li.ol_num);
                    if (on > 0 && (size_t)on < sizeof(obuf))
                        fsm_append_len(ctx, obuf, (size_t)on);
                    else
                        fsm_append_lit(ctx, "<ol>\n");
                } else {
                    fsm_append_lit(ctx, "<ol>\n");
                }
                env->ol = 1;
            }
            env->ol_delim = li.ol_delim;
            block_close_li(env, ctx);
            state->para_hard_break = 0;
            fsm_append_lit(ctx, "<li>");
            env->li_open = 1;
            env->li_tight = 1;
            env->li_indent = block_item_cols(input, lp, le, li.content_start);
            /* "1. - 2. foo" nests the same way an unordered item does. */
            if (block_item_nests(ctx, env, input, len, lp, li.content_start,
                                 le, env->li_indent))
                break;
            {
                inline_state_t ist = {0, 0, 0, 0, 0, 0};
                render_inline_range(ctx, input, len, li.content_start,
                                    block_render_end(input, li.content_start, le),
                                    1, &ist, 1);
            }
            env->li_hard_break
                = (uint8_t)(block_line_hard_break(input,
                                                 block_text_end(input,
                                                                li.content_start, le),
                                                 le)
                            ? (block_line_hard_bs(input,
                                                  block_text_end(input,
                                                                 li.content_start, le),
                                                  le) ? 2 : 1)
                            : 0);
            env->li_has_text
                = (uint8_t)(block_text_end(input, li.content_start, le)
                            > li.content_start);
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_PARA:
        default: {
            /* The classifier already stripped the leading indent and the
             * trailing run, and decided whether that run was a hard break. */
            size_t content_start = li.content_start;
            size_t content_end = li.content_end;
            int hard = li.hard_break;

            if (env->bq) {
                block_close_bq_para(env, ctx, state);
                fsm_append_lit(ctx, "</blockquote>\n");
                env->bq = 0;
            }
            block_close_lists(env, ctx);
            if (!env->para) {
                fsm_append_lit(ctx, "<p>");
                env->para = 1;
            } else if (state->para_hard_break) {
                /* The previous line ended with a hard break *and* this line
                 * continues the paragraph, so the break is real: emit it here,
                 * where the soft break would otherwise go.  Deferring it one
                 * line is what lets a break that no line follows be dropped,
                 * and one line is exactly the lookahead class T allows. */
                fsm_append_lit(ctx, "<br />\n");
            } else {
                fsm_append(ctx, '\n');
            }
            {
                inline_state_t ist;
                inline_load_from_state(state, &ist);
                render_inline_range(ctx, input, len, content_start, content_end,
                                    1, &ist, 0);
                inline_store_to_state(state, &ist);
            }
            /* "foo\" is decided by what follows: a line makes it a <br /> (the
             * backslash is consumed), the end of the block makes it literal
             * text.  Code 2 means "backslash, still undecided", and the byte
             * is emitted by whichever close path runs first. */
            state->para_hard_break = (uint8_t)(hard ? (li.hard_bs ? 2 : 1) : 0);
            pos = block_skip_line(ctx, input, len, pos);
            if (pos >= limit) {
                if (is_final)
                    block_close_para(env, ctx, state);
            } else {
                size_t nle = block_line_end(ctx, input, len, pos);
                /* The lookahead is taken from the frame's margin, like the
                 * main loop's own classification: inside an item, the next
                 * line after "bar" is "  - CST" at the nested document's edge,
                 * which is a list there, not a paragraph continuation. */
                size_t np = block_nest_pos(env, input, len, pos);
                line_info_t nli = block_classify_line_quote(ctx, input, len,
                                                           np, nle, env);
                state->pending_valid = 1;
                state->pending_pos = pos;
                state->pending_le = nle;
                state->pending_li = nli;
                if (nli.kind != LK_PARA)
                    block_close_para(env, ctx, state);
            }
            break;
        }
        }
    }

done:
    if (is_final) {
        table_close(state, ctx);
        /* Every open frame's blocks close before the outer ones: a nested list
         * ends before the item that contains it. */
        while (env->nest_depth)
            block_nest_pop(env, ctx, state);
        block_close_all(env, ctx, state);
    }

    *pos_io = pos;
    return ctx->overflow ? -1 : 0;
}

int sashidown_render(sashidown_ctx_t *ctx, const char *input, size_t len)
{
    sashidown_render_state_t state;
    size_t pos = 0;

    sashidown_render_state_init(&state);
    fsm_write_begin(ctx);
    int r = sashidown_render_incremental(ctx, &state, input, len, &pos, len, 1);
    fsm_write_end(ctx);
    return r;
}

static void trim_cell_bounds(const char *input, size_t *start, size_t *end)
{
    while (*start < *end && input[*start] == ' ')
        (*start)++;
    while (*end > *start && input[*end - 1] == ' ')
        (*end)--;
}

static void render_table_cell(sashidown_ctx_t *ctx, const char *input,
                              size_t len, size_t abs_start, size_t abs_end)
{
    trim_cell_bounds(input, &abs_start, &abs_end);
    if (abs_end <= abs_start)
        return;
    /* One pass: plain SIMD scan + memcpy / inline FSM (no pre-probe). */
    {
        inline_state_t ist = {0, 0, 0, 0, 0, 0};
        render_inline_range(ctx, input, len, abs_start, abs_end, 1, &ist, 1);
    }
}

static void render_table_row_at(sashidown_ctx_t *ctx, const char *input,
                                size_t len, size_t pos, size_t le,
                                int cols, int is_header)
{
    fsm_append_lit(ctx, "<tr>");
    size_t i = pos;
    while (i < le && (input[i] == ' ' || input[i] == '\t')) i++;
    if (i < le && input[i] == '|')
        i++;
    for (int col = 0; col < cols; col++) {
        size_t cs = i;
        while (i < le && input[i] != '|') i++;
        if (is_header) {
            fsm_append_lit(ctx, "<th>");
            render_table_cell(ctx, input, len, cs, i);
            fsm_append_lit(ctx, "</th>");
        } else {
            fsm_append_lit(ctx, "<td>");
            render_table_cell(ctx, input, len, cs, i);
            fsm_append_lit(ctx, "</td>");
        }
        if (i < le && input[i] == '|') i++;
    }
    fsm_append_lit(ctx, "</tr>\n");
}

static int render_codeblock(sashidown_ctx_t *ctx, const char *input, size_t len,
                            size_t *pos, block_env_t *nest,
                            const line_info_t *open_li,
                            size_t stop, int is_final,
                            sashidown_render_state_t *state)
{
    if (!state->in_fence) {
        int fence_len = open_li ? open_li->fence_len : state->fence_len;
        char fence_char = open_li ? open_li->fence_char : state->fence_char;
        size_t info_start = open_li ? open_li->info_start : 0;
        size_t info_end = open_li ? open_li->info_end : 0;

        fsm_append_lit(ctx, "<pre><code");
        if (info_end > info_start) {
            size_t s = info_start, e = info_start;
            while (e < info_end && input[e] != ' ' && input[e] != '\t')
                e++;
            if (e > s) {
                fsm_append_lit(ctx, " class=\"language-");
                html_escape(ctx, input + s, e - s);
                fsm_append_lit(ctx, "\"");
            }
        }
        fsm_append(ctx, '>');
        state->in_fence = 1;
        state->fence_len = fence_len;
        state->fence_char = fence_char;
        state->fence_info_start = info_start;
        state->fence_info_end = info_end;
        *pos = block_skip_line(ctx, input, len, *pos);
    }

    size_t limit = is_final ? len : stop;

    /* End of the run of lines the surrounding container owns, asked once.
     * The frames do not change while this function owns the line loop -- the
     * lines are code, nothing here pushes or pops -- so one probe answers for
     * every line, and the loop stays linear in the block's length instead of
     * re-scanning the rest of the run per line. */
    size_t run_end = len;
    if (nest && nest->nest_depth)
        run_end = block_nest_run_end(ctx, nest, input, len, *pos);

    while (*pos < len) {
        if (*pos >= limit && !is_final) {
            return 0;
        }

        /* A fence opened inside a nested container ends with it: the run of
         * lines the container owns is the nested document, so a line that
         * leaves that margin closes the fence here instead of being swallowed
         * as code.  "-" / "  -" / "  ```" / "#" is an empty code block in
         * the item and a heading after it, not a code block holding "#".
         *
         * This is decided *before* the closing-fence test: a "```" line that
         * sits left of the margin is not this block's terminator, it is a new
         * block outside the container ("+ x" / "  ```a" / " ```" is an empty
         * code block in the item and one more after it). */
        if (*pos >= run_end) {
            fsm_append_lit(ctx, "</code></pre>\n");
            state->in_fence = 0;
            return 0;
        }
        int fl = 0;
        char fc = 0;
        if (block_is_fence(input, len, *pos, &fl, &fc) &&
            fc == state->fence_char && fl >= state->fence_len) {
            /* Closing fence: info string must be empty (CommonMark). */
            size_t is, ie;
            block_fence_info_range(input, len, *pos, fl, fc, &is, &ie);
            if (ie <= is) {
                *pos = block_skip_line(ctx, input, len, *pos);
                fsm_append_lit(ctx, "</code></pre>\n");
                state->in_fence = 0;
                return 0;
            }
        }
        size_t le = block_line_end(ctx, input, len, *pos);
        /* The code body is read from the block's margin: inside a list item or
         * a quote the item's padding is not part of the code. */
        size_t bs = nest ? block_nest_pos(nest, input, len, *pos) : *pos;
        html_escape(ctx, input + bs, le - bs);
        /* Every line of a nested document ends with a newline, even the last
         * one: the frame reads a run of lines out of the middle of the file,
         * and the run always carries its terminating newline.  At the top
         * level the final line has none, which is why the test is a
         * disjunction rather than `1`. */
        if (le < len || (nest && nest->nest_depth))
            fsm_append(ctx, '\n');
        *pos = block_skip_line(ctx, input, len, *pos);
    }

    if (is_final && state->in_fence) {
        fsm_append_lit(ctx, "</code></pre>\n");
        state->in_fence = 0;
    }
    return 0;
}

/* Start of the line `pos` sits in. */
static size_t block_line_start(const char *input, size_t pos)
{
    while (pos > 0 && input[pos - 1] != '\n')
        pos--;
    return pos;
}

/* Emit `input[from:to]` as formula text.  A nested document was dedented as a
 * whole string by the reference implementation, so every one of its lines
 * loses the frame's margin -- including the lines of a math block, where the
 * indentation is otherwise content.  At the top level this is one append. */
static void block_emit_range(sashidown_ctx_t *ctx, block_env_t *nest,
                             const char *input, size_t len,
                             size_t from, size_t to)
{
    if (!nest || !nest->nest_depth) {
        fsm_append_len(ctx, input + from, to - from);
        return;
    }
    while (from < to) {
        size_t le = block_line_end(ctx, input, len, from);
        size_t seg = le < to ? le : to;
        size_t ls = block_line_start(input, from);
        size_t cs = block_nest_pos(nest, input, len, ls);
        if (cs < from)
            cs = from;
        if (cs > seg)
            cs = seg;
        if (seg > cs)
            fsm_append_len(ctx, input + cs, seg - cs);
        from = seg;
        /* Every full line of the run keeps its terminator, an all-blank one
         * included: inside a formula a blank source line is a blank formula
         * line, so it must not collapse into the one before it. */
        if (seg == le && le < len && input[le] == '\n') {
            fsm_append(ctx, '\n');
            from = block_skip_line(ctx, input, len, le);
        }
    }
}

/* The frame's own "does this line still belong" rule, applied to the lines a
 * formula consumed.
 *
 * A multi-line formula swallows its body, so the line loop never sees those
 * lines and the frame keeps the open-paragraph bit it had before them.  The
 * batch path is unaffected (it re-probes the whole run), but the streaming
 * path meets the line *after* the body as a fresh line and asks the frame:
 * "- $$" / "  x" / "y $$" must keep "y $$" in the item, exactly as cmark and
 * the batch output do, and the answer is what the same rule says for the
 * body's last line.
 *
 * Blank lines and non-paragraph lines are decided here too -- that is why the
 * whole rule runs instead of setting the bit: a formula body ending in a blank
 * line leaves no paragraph open, so the next unindented line still leaves the
 * container. */
static void block_nest_formula_body(sashidown_ctx_t *ctx, block_env_t *nest,
                                    const char *input, size_t len,
                                    size_t start, size_t end)
{
    size_t p = start;
    if (!nest || !nest->nest_depth)
        return;
    /* `start` is the opener's line, mid-line: the opener is a block opener,
     * not a paragraph line, so the body starts on the next line. */
    if (p > 0 && input[p - 1] != '\n')
        p = block_skip_line(ctx, input, len, p);
    while (p < end) {
        size_t le = block_line_end(ctx, input, len, p);
        if (le >= len || le > end)
            break; /* the line has no newline yet: it is not decided */
        (void)block_nest_holds(ctx, nest, input, len, p, le);
        p = block_skip_line(ctx, input, len, p);
    }
}

static int render_latex_block_multiline(sashidown_ctx_t *ctx, const char *input, size_t len,
                                        size_t *pos, block_env_t *nest,
                                        size_t stop, int is_final,
                                        sashidown_render_state_t *state)
{
    size_t i;
    if (!state->in_latex_block) {
        fsm_append_lit(ctx, "<p>$$");
        state->in_latex_block = 1;
        /* Remembered here, not recovered from `start` later: a soft stop can
         * land between this line and the closing "$$", and then the call that
         * finds the close has no idea which line the formula opened on. */
        state->latex_open_line = block_line_start(input, *pos);
        /* Past the opening "$$", measured from the line as the container sees
         * it: inside a frame the padding before the marker is not formula
         * text, so "  $$b$$" is "b$$" beginning two bytes later. */
        i = (nest ? block_nest_pos(nest, input, len, *pos) : *pos) + 2;
    } else {
        i = *pos;
    }

    size_t start = i;
    size_t limit = is_final ? len : stop;
    int run_ended = 0;

    /* A math block opened inside a container ends with the container's run:
     * the run is the nested document, so a line that leaves the margin is not
     * part of the formula.  The probe starts at the *line* start: `i` is two
     * bytes in (past the opening "$$"), and a run measured from there would
     * cut the line in half. */
    if (nest && nest->nest_depth) {
        /* The probe starts at the *line* start, not at `*pos`: a resumed
         * formula is called with `*pos` past the opening "$$" (or past a soft
         * stop in the middle of the opener's line), and a run measured from
         * there cannot strip the frame's margin -- it reads the line as
         * "does not reach" and ends the run on the spot, closing a formula
         * that the batch renderer keeps open. */
        size_t lstart = *pos;
        while (lstart > 0 && input[lstart - 1] != '\n')
            lstart--;
        size_t run_end = block_nest_run_end(ctx, nest, input, len, lstart);
        if (run_end < limit) {
            limit = run_end;
            /* The container ends here, so the formula ends here too -- and
             * that is a confirmed decision (it was taken from a complete
             * line), which is why the block is closed below even mid-stream.
             * Holding it open would leave "<p>$$…" unterminated while the
             * item's "</li>" goes out, and the emission would stop being a
             * prefix of the batch output. */
            run_ended = 1;
        }
        if (limit < i)
            limit = i;
    }

    while (i < len) {
        if (!is_final && i >= limit) {
            if (i > start)
                block_emit_range(ctx, nest, input, len, start, i);
            block_nest_formula_body(ctx, nest, input, len, start, i);
            *pos = i;
            return 0;
        }
        /* `limit` is `len` at EOF, so this is the same number on the flat
         * path; inside a container it is the end of the container's run, which
         * applies whether or not the input is final. */
        size_t scan_end = limit < len ? limit : len;
        if (i >= scan_end) {
            if (i > start)
                block_emit_range(ctx, nest, input, len, start, i);
            if (!is_final)
                block_nest_formula_body(ctx, nest, input, len, start, i);
            *pos = i;
            if ((is_final || run_ended) && state->in_latex_block) {
                fsm_append_lit(ctx, "$$</p>\n");
                state->in_latex_block = 0;
            }
            return 0;
        }
        const char *hitp = memchr(input + i, '$', scan_end - i);
        if (!hitp) {
            if (scan_end > start)
                block_emit_range(ctx, nest, input, len, start, scan_end);
            /* A nested document is a run of *lines*, so its last line ends
             * with a newline whether or not the source byte after it does.
             * Without this the formula loses its final newline inside a
             * container. */
            /* An unterminated last line keeps the newline its source line
             * would have had -- unless that line is only spaces, which a
             * nested document dedents away (the reference strips the item's
             * margin from the whole string, blank tail included). */
            if (scan_end == len && nest && nest->nest_depth) {
                /* The nested document always ends with a newline, so a
                 * formula running to the end of it gets one -- unless the
                 * text already ended with a line break (a blank tail the
                 * dedent made empty). */
                size_t tail = scan_end;
                while (tail > start
                       && (input[tail - 1] == ' ' || input[tail - 1] == '\t'))
                    tail--;
                if (tail <= start || input[tail - 1] != '\n')
                    fsm_append(ctx, '\n');
            }
            if (!is_final)
                block_nest_formula_body(ctx, nest, input, len, start, scan_end);
            *pos = scan_end;
            if ((is_final || run_ended) && state->in_latex_block) {
                fsm_append_lit(ctx, "$$</p>\n");
                state->in_latex_block = 0;
            }
            return 0;
        }
        i = (size_t)(hitp - input);
        if (i + 1 < len && input[i + 1] == '$') {
            /* Closing $$ must lie fully before soft-stop when incremental. */
            if (!is_final && i + 1 >= limit) {
                if (limit > start)
                    fsm_append_len(ctx, input + start, limit - start);
                block_nest_formula_body(ctx, nest, input, len, start, limit);
                *pos = limit;
                return 0;
            }
            if (i > start)
                block_emit_range(ctx, nest, input, len, start, i);
            fsm_append_lit(ctx, "$$</p>\n");
            /* What a following unindented line joins depends on where the
             * formula ended, not on the opener: a block that spanned lines
             * leaves a paragraph of the nested document open ("1. $$" / "  x$$"
             * / "$" keeps the "$" in the item), one closed on the opener's own
             * line does not ("- $$x$$ y" then "z" is outside). */
            if (nest && nest->nest_depth)
                nest->nest[nest->nest_depth - 1].nest_open
                    = (uint8_t)(state->latex_open_line
                                != block_line_start(input, i));
            i += 2;
            if (i < len && input[i] == '\n')
                i++;
            *pos = i;
            state->in_latex_block = 0;
            return 0;
        }
        i++;
    }

    if (i > start)
        block_emit_range(ctx, nest, input, len, start, i);
    *pos = i;

    if (is_final && state->in_latex_block) {
        /* The nested document always ends with a newline, so a formula that
         * runs to the end of the source keeps the one its last line has. */
        if (nest && nest->nest_depth
            && (i == 0 || input[i - 1] != '\n'))
            fsm_append(ctx, '\n');
        fsm_append_lit(ctx, "$$</p>\n");
        state->in_latex_block = 0;
    }
    return 0;
}
