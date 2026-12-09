#include "render_json.h"
/* Structured (JSON) rendering for a client that wants blocks and inline runs
 * rather than HTML.  Like the terminal renderer it is a *presentation* of the
 * flat block loop: no container frames, so nesting arrives as a sibling and a
 * lazy continuation line as a top-level paragraph.  The contract-bearing
 * renderer is render.c's HTML path; see the note at the top of render_ansi.c. */
#include "block_scan.h"
#include "table_stats.h"
#include "fsm.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t bold;
    uint8_t italic;
    uint8_t code;
    uint8_t latex;
    uint8_t strike;
} json_inline_t;

typedef struct {
    uint8_t ul;
    uint8_t ol;
    uint8_t bq;
    uint8_t para;
    int     need_comma;
} json_env_t;

static void json_comma(sashidown_ctx_t *ctx, json_env_t *env)
{
    if (env->need_comma)
        fsm_append(ctx, ',');
    env->need_comma = 1;
}

static void json_escape(sashidown_ctx_t *ctx, const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        size_t j = i;
        while (j < n) {
            if (CH_JSON_ESCAPE[(unsigned char)s[j]])
                break;
            j++;
        }
        if (j > i)
            fsm_append_len(ctx, s + i, j - i);
        if (j >= n)
            break;
        switch (s[j]) {
        case '"':  fsm_append_lit(ctx, "\\\""); break;
        case '\\': fsm_append_lit(ctx, "\\\\"); break;
        case '\n': fsm_append_lit(ctx, "\\n"); break;
        case '\r': fsm_append_lit(ctx, "\\r"); break;
        case '\t': fsm_append_lit(ctx, "\\t"); break;
        default: {
            char buf[7];
            int m = snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)s[j]);
            if (m > 0)
                fsm_append_len(ctx, buf, (size_t)m);
            break;
        }
        }
        i = j + 1;
    }
}

static void json_event_simple(sashidown_ctx_t *ctx, json_env_t *env, const char *t)
{
    json_comma(ctx, env);
    fsm_append_lit(ctx, "{\"t\":\"");
    fsm_append_str(ctx, t);
    fsm_append_lit(ctx, "\"}");
}

static void json_event_text(sashidown_ctx_t *ctx, json_env_t *env,
                            const char *s, size_t n)
{
    if (n == 0)
        return;
    json_comma(ctx, env);
    fsm_append_lit(ctx, "{\"t\":\"text\",\"v\":\"");
    json_escape(ctx, s, n);
    fsm_append_lit(ctx, "\"}");
}

static void json_event_heading(sashidown_ctx_t *ctx, json_env_t *env, int level)
{
    json_comma(ctx, env);
    char buf[48];
    int n = snprintf(buf, sizeof(buf), "{\"t\":\"heading\",\"level\":%d}", level);
    if (n > 0)
        fsm_append_len(ctx, buf, (size_t)n);
}

static void json_close_lists(sashidown_ctx_t *ctx, json_env_t *env)
{
    if (env->ul) {
        json_event_simple(ctx, env, "ul_end");
        env->ul = 0;
    }
    if (env->ol) {
        json_event_simple(ctx, env, "ol_end");
        env->ol = 0;
    }
}

static void json_close_para(sashidown_ctx_t *ctx, json_env_t *env)
{
    if (env->para) {
        json_event_simple(ctx, env, "para_end");
        env->para = 0;
    }
}

static void json_close_bq(sashidown_ctx_t *ctx, json_env_t *env)
{
    if (env->bq) {
        json_event_simple(ctx, env, "bq_end");
        env->bq = 0;
    }
}

static void json_close_all(sashidown_ctx_t *ctx, json_env_t *env)
{
    json_close_lists(ctx, env);
    json_close_para(ctx, env);
    json_close_bq(ctx, env);
}

static int json_render_link(sashidown_ctx_t *ctx, json_env_t *env,
                            const char *input, size_t len,
                            size_t *pos, int is_image)
{
    size_t i = *pos + 1;
    if (is_image) {
        if (i >= len || input[i] != '[')
            return 0;
        i++;
    }
    size_t text_start = i;
    i = block_scan_until_byte(input, len, i, ']');
    if (i >= len || input[i] != ']') return 0;
    size_t text_end = i;
    i++;
    if (i >= len || input[i] != '(') return 0;
    i++;
    size_t url_start = i;
    i = block_scan_until_byte(input, len, i, ')');
    if (i >= len) return 0;

    json_comma(ctx, env);
    if (is_image)
        fsm_append_lit(ctx, "{\"t\":\"image\",\"alt\":\"");
    else
        fsm_append_lit(ctx, "{\"t\":\"link\",\"text\":\"");
    json_escape(ctx, input + text_start, text_end - text_start);
    fsm_append_lit(ctx, "\",\"href\":\"");
    json_escape(ctx, input + url_start, i - url_start);
    fsm_append_lit(ctx, "\"}");
    *pos = i + 1;
    return 1;
}

static void json_flush_text(sashidown_ctx_t *ctx, json_env_t *env,
                            const char *input, size_t *text_start, size_t i)
{
    if (i > *text_start)
        json_event_text(ctx, env, input + *text_start, i - *text_start);
    *text_start = i;
}

/* Same flanking rule as the ANSI presentation path: `_` needs a non-word
   neighbour on the side it faces, `*` may pair intraword. */
static int json_word_byte(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}

static int json_space_byte(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static int json_delim_ok(const char *s, size_t i, size_t end, size_t run,
                         int underscore, int opening)
{
    unsigned char prev = i ? (unsigned char)s[i - 1] : 0;
    unsigned char next = i + run < end ? (unsigned char)s[i + run] : 0;
    if (opening) {
        if (next == 0 || json_space_byte(next))
            return 0;
        return underscore ? !json_word_byte(prev) : 1;
    }
    if (prev == 0 || json_space_byte(prev))
        return 0;
    return underscore ? !json_word_byte(next) : 1;
}

static void json_render_inline(sashidown_ctx_t *ctx, json_env_t *env,
                               const char *input, size_t len,
                               size_t start, size_t end)
{
    json_inline_t st = {0, 0, 0, 0, 0};
    size_t i = start;
    size_t text_start = start;

    while (i < end) {
        if (st.latex) {
            size_t j = block_scan_until_byte(input, end, i, '$');
            if (j < end) {
                json_flush_text(ctx, env, input, &text_start, i);
                /* include opening $ already emitted into latex stream via text */
                json_event_text(ctx, env, input + i - 1, (j + 1) - (i - 1));
                st.latex = 0;
                i = j + 1;
                text_start = i;
            } else {
                i = j;
            }
            continue;
        }

        if (st.code) {
            size_t j = block_scan_until_byte(input, end, i, '`');
            if (j > i)
                json_event_text(ctx, env, input + i, j - i);
            if (j < end) {
                json_event_simple(ctx, env, "code_off");
                st.code = 0;
                i = j + 1;
                text_start = i;
            } else {
                i = j;
                text_start = i;
            }
            continue;
        }

        unsigned char ch = (unsigned char)input[i];

        if ((ch & 0x80) == 0) {
            size_t j = block_scan_plain_ascii(input, end, i);
            if (j > i) {
                i = j;
                if (i >= end)
                    break;
                ch = (unsigned char)input[i];
            }
        } else {
            size_t j = block_scan_utf8_run(input, end, i);
            if (j > i) {
                i = j;
                continue;
            }
        }

        if (ch == '$' && i + 1 < end && input[i + 1] == '$') {
            size_t j = block_scan_until_2byte(input, end, i + 2, '$', '$');
            if (j < end)
                j += 2;
            json_flush_text(ctx, env, input, &text_start, i);
            json_event_text(ctx, env, input + i, j - i);
            i = j;
            text_start = i;
            continue;
        }

        if (ch == '$') {
            json_flush_text(ctx, env, input, &text_start, i);
            st.latex = 1;
            i++;
            text_start = i;
            continue;
        }

        if (ch == '!' && i + 1 < end && input[i + 1] == '[') {
            size_t save = i;
            json_flush_text(ctx, env, input, &text_start, i);
            if (json_render_link(ctx, env, input, len, &i, 1)) {
                text_start = i;
                continue;
            }
            i = save;
        }

        if (ch == '[') {
            size_t save = i;
            json_flush_text(ctx, env, input, &text_start, i);
            if (json_render_link(ctx, env, input, len, &i, 0)) {
                text_start = i;
                continue;
            }
            i = save;
        }

        if (ch == '\\' && i + 1 < end) {
            unsigned char next = (unsigned char)input[i + 1];
            if ((next >= 0x21 && next <= 0x2F) ||
                (next >= 0x3A && next <= 0x40) ||
                (next >= 0x5B && next <= 0x60) ||
                (next >= 0x7B && next <= 0x7E)) {
                json_flush_text(ctx, env, input, &text_start, i);
                json_event_text(ctx, env, input + i + 1, 1);
                i += 2;
                text_start = i;
                continue;
            }
        }

        if ((ch == '*' || ch == '_') && i + 1 < end && input[i + 1] == (char)ch) {
            if (json_delim_ok(input, i, end, 2, ch == '_', !st.bold)) {
                json_flush_text(ctx, env, input, &text_start, i);
                json_event_simple(ctx, env, st.bold ? "strong_off" : "strong_on");
                st.bold = !st.bold;
                i += 2;
                text_start = i;
                continue;
            }
        }

        if (ch == '~' && i + 1 < end && input[i + 1] == '~') {
            json_flush_text(ctx, env, input, &text_start, i);
            json_event_simple(ctx, env, st.strike ? "strike_off" : "strike_on");
            st.strike = !st.strike;
            i += 2;
            text_start = i;
            continue;
        }

        if (ch == '*' || ch == '_') {
            if (json_delim_ok(input, i, end, 1, ch == '_', !st.italic)) {
                json_flush_text(ctx, env, input, &text_start, i);
                json_event_simple(ctx, env, st.italic ? "emph_off" : "emph_on");
                st.italic = !st.italic;
                i++;
                text_start = i;
                continue;
            }
        }

        if (ch == '`') {
            json_flush_text(ctx, env, input, &text_start, i);
            json_event_simple(ctx, env, "code_on");
            st.code = 1;
            i++;
            text_start = i;
            continue;
        }

        /* special char that was a scan stop — keep accumulating as text */
        i++;
    }

    json_flush_text(ctx, env, input, &text_start, i);

    if (st.bold)   json_event_simple(ctx, env, "strong_off");
    if (st.italic) json_event_simple(ctx, env, "emph_off");
    if (st.code)   json_event_simple(ctx, env, "code_off");
    if (st.strike) json_event_simple(ctx, env, "strike_off");
}

static void trim_cell(const char *input, size_t *start, size_t *end)
{
    while (*start < *end && input[*start] == ' ')
        (*start)++;
    while (*end > *start && input[*end - 1] == ' ')
        (*end)--;
}

static void json_table_row_at(sashidown_ctx_t *ctx, json_env_t *env,
                              const char *input, size_t len,
                              size_t pos, size_t le, int cols, int is_header)
{
    json_event_simple(ctx, env, is_header ? "tr_header" : "tr");
    size_t i = pos;
    while (i < le && (input[i] == ' ' || input[i] == '\t')) i++;
    if (i < le && input[i] == '|')
        i++;
    for (int col = 0; col < cols; col++) {
        size_t cs = i;
        while (i < le && input[i] != '|') i++;
        size_t ce = i;
        trim_cell(input, &cs, &ce);
        json_event_simple(ctx, env, is_header ? "th" : "td");
        json_render_inline(ctx, env, input, len, cs, ce);
        json_event_simple(ctx, env, is_header ? "th_end" : "td_end");
        if (i < le && input[i] == '|') i++;
    }
    json_event_simple(ctx, env, "tr_end");
}

/* Scheme C (batch): header+sep commit, body one-pass. */
static int json_try_consume_table(sashidown_ctx_t *ctx, json_env_t *env,
                                  const char *input, size_t len,
                                  size_t pos, size_t le, size_t *pos_io)
{
    int has_pipe = 0;
    int cols = table_count_cols(input + pos, le - pos, &has_pipe);
    if (!has_pipe)
        return 0;
    if (le >= len || input[le] != '\n')
        return 0;

    size_t next = le + 1;
    if (next >= len)
        return 0;
    size_t nle = block_line_end(ctx, input, len, next);
    if (!table_is_separator_row(input + next, nle - next)) {
        block_line_seek(ctx, pos);
        return 0;
    }

    json_close_all(ctx, env);
    json_event_simple(ctx, env, "table");
    json_table_row_at(ctx, env, input, len, pos, le, cols, 1);
    pos = block_skip_line(ctx, input, len, next);

    while (pos < len) {
        size_t ble = block_line_end(ctx, input, len, pos);
        int empty = (pos == ble || (pos + 1 == ble && input[pos] == '\r'));
        if (empty)
            break;
        size_t blen = ble - pos;
        if (!memchr(input + pos, '|', blen) ||
            table_is_separator_row(input + pos, blen))
            break;
        json_table_row_at(ctx, env, input, len, pos, ble, cols, 0);
        pos = block_skip_line(ctx, input, len, pos);
    }
    json_event_simple(ctx, env, "table_end");
    *pos_io = pos;
    return 1;
}

static void json_render_codeblock(sashidown_ctx_t *ctx, json_env_t *env,
                                  const char *input, size_t len,
                                  size_t *pos, int fence_len, char fence_char)
{
    json_event_simple(ctx, env, "fence");
    *pos = block_skip_line(ctx, input, len, *pos);
    while (*pos < len) {
        int fl = 0;
        char fc = 0;
        if (block_is_fence(input, len, *pos, &fl, &fc) &&
            fc == fence_char && fl >= fence_len) {
            size_t is, ie;
            block_fence_info_range(input, len, *pos, fl, fc, &is, &ie);
            if (ie <= is) {
                *pos = block_skip_line(ctx, input, len, *pos);
                break;
            }
        }
        size_t le = block_line_end(ctx, input, len, *pos);
        json_event_text(ctx, env, input + *pos, le - *pos);
        if (le < len)
            json_event_text(ctx, env, "\n", 1);
        *pos = block_skip_line(ctx, input, len, *pos);
    }
    json_event_simple(ctx, env, "fence_end");
}

static void json_render_latex_block(sashidown_ctx_t *ctx, json_env_t *env,
                                    const char *input, size_t len,
                                    size_t *pos)
{
    size_t i = *pos + 2;
    size_t start = i;
    while (i + 1 < len) {
        if (input[i] == '$' && input[i + 1] == '$') {
            json_comma(ctx, env);
            fsm_append_lit(ctx, "{\"t\":\"latex_block\",\"v\":\"");
            json_escape(ctx, input + start, i - start);
            fsm_append_lit(ctx, "\"}");
            i += 2;
            if (i < len && input[i] == '\n') i++;
            *pos = i;
            return;
        }
        i++;
    }
    json_comma(ctx, env);
    fsm_append_lit(ctx, "{\"t\":\"latex_block\",\"v\":\"");
    json_escape(ctx, input + start, (i < len ? i : len) - start);
    fsm_append_lit(ctx, "\"}");
    *pos = len;
}

int sashidown_render_json(sashidown_ctx_t *ctx, const char *input, size_t len)
{
    json_env_t env;
    memset(&env, 0, sizeof(env));
    size_t pos = 0;

    fsm_write_begin(ctx);
    fsm_append(ctx, '[');

    while (pos < len) {
        size_t le = block_line_end(ctx, input, len, pos);
        if (pos == le || (pos + 1 == le && input[pos] == '\r')) {
            json_close_all(ctx, &env);
            pos = block_skip_line(ctx, input, len, pos);
            continue;
        }

        if (memchr(input + pos, '|', le - pos) != NULL) {
            size_t newt = 0;
            if (json_try_consume_table(ctx, &env, input, len, pos, le, &newt)) {
                pos = newt;
                block_line_seek(ctx, pos);
                continue;
            }
        }

        line_info_t li = block_classify_line(ctx, input, len, pos, le);

        if (li.kind == LK_PARA) {
            line_info_t sli;
            size_t send = 0;
            int sr = block_try_setext(ctx, input, len, pos, le, len, 1, &sli, &send);
            if (sr > 0) {
                json_close_all(ctx, &env);
                json_event_heading(ctx, &env, sli.heading_level);
                json_render_inline(ctx, &env, input, len, sli.content_start, sli.content_end);
                json_event_simple(ctx, &env, "heading_end");
                pos = send;
                block_line_seek(ctx, pos);
                continue;
            }
        }

        switch (li.kind) {
        case LK_EMPTY:
            json_close_all(ctx, &env);
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_HR:
            json_close_all(ctx, &env);
            json_event_simple(ctx, &env, "hr");
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_FENCE:
            json_close_all(ctx, &env);
            json_render_codeblock(ctx, &env, input, len, &pos, li.fence_len, li.fence_char);
            break;

        case LK_LATEX_LINE:
            json_close_all(ctx, &env);
            json_comma(ctx, &env);
            fsm_append_lit(ctx, "{\"t\":\"latex_block\",\"v\":\"");
            json_escape(ctx, input + li.content_start,
                        li.content_end - li.content_start);
            fsm_append_lit(ctx, "\"}");
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_LATEX_BLOCK:
            json_close_all(ctx, &env);
            json_render_latex_block(ctx, &env, input, len, &pos);
            break;

        case LK_HEADING:
            json_close_all(ctx, &env);
            json_event_heading(ctx, &env, li.heading_level);
            json_render_inline(ctx, &env, input, len, li.content_start, le);
            json_event_simple(ctx, &env, "heading_end");
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_BQ:
            json_close_lists(ctx, &env);
            json_close_para(ctx, &env);
            if (!env.bq) {
                json_event_simple(ctx, &env, "bq");
                env.bq = 1;
            }
            json_event_simple(ctx, &env, "para");
            json_render_inline(ctx, &env, input, len, li.content_start, le);
            json_event_simple(ctx, &env, "para_end");
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_UL:
            json_close_para(ctx, &env);
            json_close_bq(ctx, &env);
            if (env.ol) {
                json_event_simple(ctx, &env, "ol_end");
                env.ol = 0;
            }
            if (!env.ul) {
                json_event_simple(ctx, &env, "ul");
                env.ul = 1;
            }
            json_event_simple(ctx, &env, "li");
            if (li.task == 1)
                json_event_simple(ctx, &env, "task_unchecked");
            else if (li.task == 2)
                json_event_simple(ctx, &env, "task_checked");
            json_render_inline(ctx, &env, input, len, li.content_start, le);
            json_event_simple(ctx, &env, "li_end");
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_OL:
            json_close_para(ctx, &env);
            json_close_bq(ctx, &env);
            if (env.ul) {
                json_event_simple(ctx, &env, "ul_end");
                env.ul = 0;
            }
            if (!env.ol) {
                json_event_simple(ctx, &env, "ol");
                env.ol = 1;
            }
            json_event_simple(ctx, &env, "li");
            json_render_inline(ctx, &env, input, len, li.content_start, le);
            json_event_simple(ctx, &env, "li_end");
            pos = block_skip_line(ctx, input, len, pos);
            break;

        case LK_PARA:
        default:
            json_close_bq(ctx, &env);
            json_close_lists(ctx, &env);
            if (!env.para) {
                json_event_simple(ctx, &env, "para");
                env.para = 1;
            } else {
                json_event_text(ctx, &env, "\n", 1);
            }
            json_render_inline(ctx, &env, input, len, pos, le);
            pos = block_skip_line(ctx, input, len, pos);
            if (pos >= len) {
                json_close_para(ctx, &env);
            } else {
                size_t nle = block_line_end(ctx, input, len, pos);
                line_info_t nli = block_classify_line(ctx, input, len, pos, nle);
                if (nli.kind != LK_PARA)
                    json_close_para(ctx, &env);
            }
            break;
        }

        if (ctx->overflow) {
            fsm_write_end(ctx);
            return -1;
        }
    }

    json_close_all(ctx, &env);
    fsm_append(ctx, ']');
    fsm_write_end(ctx);
    return ctx->overflow ? -1 : 0;
}
