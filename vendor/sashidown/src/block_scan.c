#include "block_scan.h"
#include <string.h>

/* Leading-whitespace width in columns with CommonMark's four-column tab stops,
 * and the index of the first non-blank byte.  A tab advances to the next
 * multiple of four *from the current column*, which is why this cannot be a
 * byte count: `  \t` and `\t  ` are both four columns, ` \t` is not. */
size_t block_indent_cols(const char *input, size_t pos, size_t le, size_t *first)
{
    size_t col = 0, i = pos;
    while (i < le) {
        if (input[i] == ' ') {
            col++;
        } else if (input[i] == '\t') {
            col += 4 - (col % 4);
        } else {
            break;
        }
        i++;
    }
    if (first)
        *first = i;
    return col;
}

int block_count_heading(const char *input, size_t len, size_t pos, size_t *content_start)
{
    size_t i = pos;
    int level = 0;
    while (i < len && input[i] == '#') {
        level++;
        i++;
    }
    if (level == 0 || level > 6) return 0;
    if (i < len && input[i] != ' ' && input[i] != '\t' && input[i] != '\n'
        && input[i] != '\r')
        return 0;
    while (i < len && (input[i] == ' ' || input[i] == '\t')) i++;
    *content_start = i;
    return level;
}

size_t block_strip_atx_closing(const char *input, size_t start, size_t le)
{
    /* Trailing whitespace first ("### foo ###   " closes), then a run of '#'
     * that reaches back to whitespace or to the start; a run glued to a
     * non-blank ("### foo###") is content. */
    size_t end = le;
    while (end > start && (input[end - 1] == ' ' || input[end - 1] == '\t'
                           || input[end - 1] == '\r'))
        end--;
    size_t j = end;
    while (j > start && input[j - 1] == '#')
        j--;
    if (j == end)
        return end; /* no closing run */
    if (j != start && input[j - 1] != ' ' && input[j - 1] != '\t')
        return end; /* glued to text: literal */
    while (j > start && (input[j - 1] == ' ' || input[j - 1] == '\t'))
        j--;
    return j;
}

int block_is_fence(const char *input, size_t len, size_t pos,
                   int *fence_len, char *fence_char)
{
    size_t i = pos;
    while (i < len && (input[i] == ' ' || input[i] == '\t')) i++;
    if (i + 2 >= len) return 0;
    char ch = input[i];
    if (ch != '`' && ch != '~') return 0;
    if (input[i + 1] != ch || input[i + 2] != ch) return 0;
    int fl = 3;
    i += 3;
    while (i < len && input[i] == ch) { fl++; i++; }
    *fence_len = fl;
    if (fence_char)
        *fence_char = ch;
    return 1;
}

void block_fence_info_range(const char *input, size_t len, size_t pos,
                            int fence_len, char fence_char,
                            size_t *info_start, size_t *info_end)
{
    size_t i = pos;
    while (i < len && (input[i] == ' ' || input[i] == '\t')) i++;
    i += (size_t)fence_len;
    (void)fence_char;
    while (i < len && (input[i] == ' ' || input[i] == '\t')) i++;
    *info_start = i;
    size_t end = i;
    while (end < len && input[end] != '\n' && input[end] != '\r')
        end++;
    while (end > *info_start &&
           (input[end - 1] == ' ' || input[end - 1] == '\t'))
        end--;
    *info_end = end;
}

int block_is_thematic_break(const char *input, size_t pos, size_t le)
{
    size_t i;
    if (block_indent_cols(input, pos, le, &i) >= 4) return 0;
    if (i >= le) return 0;

    char marker = input[i];
    if (marker != '*' && marker != '-' && marker != '_') return 0;

    int count = 0;
    for (; i < le; i++) {
        char c = input[i];
        if (c == marker) {
            count++;
        } else if (c == ' ' || c == '\t') {
            continue;
        } else if (c == '\r') {
            continue;
        } else {
            return 0;
        }
    }
    return count >= 3;
}

int block_is_setext_underline(const char *input, size_t pos, size_t le, int *level)
{
    size_t i;
    if (block_indent_cols(input, pos, le, &i) >= 4) return 0;
    if (i >= le) return 0;

    char marker = input[i];
    if (marker != '=' && marker != '-') return 0;

    size_t start = i;
    while (i < le && input[i] == marker) i++;
    if (i == start) return 0;
    while (i < le && (input[i] == ' ' || input[i] == '\t' || input[i] == '\r'))
        i++;
    if (i < le) return 0;

    /* Thematic-break-looking '---' is still a valid setext underline when
     * paired with a preceding text line (caller decides context). */
    if (level)
        *level = (marker == '=') ? 1 : 2;
    return 1;
}

int block_is_blockquote(const char *input, size_t len, size_t pos, size_t *content_start)
{
    size_t i;
    if (block_indent_cols(input, pos, len, &i) >= 4) return 0;
    if (i >= len || input[i] != '>') return 0;
    i++;
    if (i < len && input[i] == ' ') i++;
    *content_start = i;
    return 1;
}

int block_is_ul(const char *input, size_t len, size_t pos, size_t *content_start,
                char *marker)
{
    size_t i;
    if (block_indent_cols(input, pos, len, &i) >= 4) return 0;
    if (i >= len) return 0;
    if (input[i] != '-' && input[i] != '*' && input[i] != '+') return 0;
    char m = input[i];
    /* The marker may end the line ("-" alone is an empty item) or be followed
     * by spaces; CommonMark allows one to four of them before the content, and
     * five or more mean the content starts at a one-space offset (which then
     * reads as an indented code block, a block L0 does not have). */
    i++;
    size_t sp = 0;
    while (i + sp < len && (input[i + sp] == ' ' || input[i + sp] == '\t'))
        sp++;
    if (i + sp < len && input[i + sp] != '\r' && input[i + sp] != '\n') {
        if (sp == 0)
            return 0; /* "-foo" is text, not a marker */
        i += sp <= 4 ? sp : 1;
    } else {
        i += sp; /* empty item: no text on this line */
    }
    if (marker)
        *marker = m;
    *content_start = i;
    return 1;
}

int block_parse_task_marker(const char *input, size_t len, size_t content_start,
                            int *task, size_t *text_start)
{
    size_t i = content_start;
    if (i + 3 > len) return 0;
    if (input[i] != '[') return 0;
    char mark = input[i + 1];
    if (input[i + 2] != ']') return 0;
    if (mark != ' ' && mark != 'x' && mark != 'X') return 0;
    i += 3;
    if (i < len && input[i] == ' ') i++;
    *task = (mark == ' ') ? 1 : 2;
    *text_start = i;
    return 1;
}

int block_is_ol(const char *input, size_t len, size_t pos, size_t *content_start, int *num,
                char *delim)
{
    size_t i;
    if (block_indent_cols(input, pos, len, &i) >= 4) return 0;
    size_t num_start = i;
    { unsigned char c = (unsigned char)input[i];
      if (i >= len || c < '0' || c > '9') return 0; }
    while (i < len) {
        unsigned char c = (unsigned char)input[i];
        if (c < '0' || c > '9') break;
        i++;
    }
    /* CommonMark caps the marker at nine digits; "1234567890." is a paragraph. */
    if (i - num_start > 9) return 0;
    if (i >= len || (input[i] != '.' && input[i] != ')')) return 0;
    size_t digits_end = i;
    i++;
    size_t sp = 0;
    while (i + sp < len && (input[i + sp] == ' ' || input[i + sp] == '\t'))
        sp++;
    if (i + sp < len && input[i + sp] != '\r' && input[i + sp] != '\n') {
        if (sp == 0)
            return 0; /* "1.foo" is text */
        i += sp <= 4 ? sp : 1;
    } else {
        i += sp; /* empty item */
    }
    *num = 0;
    for (size_t j = num_start; j < digits_end; j++)
        *num = *num * 10 + (input[j] - '0');
    if (delim)
        *delim = input[digits_end];
    *content_start = i;
    return 1;
}

int block_line_starts_table(const char *input, size_t len, size_t pos)
{
    size_t i = pos;
    while (i < len && (input[i] == ' ' || input[i] == '\t')) i++;
    if (i >= len) return 0;
    /* GFM: leading '|' OR a pipe somewhere on the line with a separator below.
     * Cheap reject: must contain '|' before newline. */
    const char *nl = memchr(input + i, '\n', len - i);
    size_t line_len = nl ? (size_t)(nl - (input + i)) : (len - i);
    return memchr(input + i, '|', line_len) != NULL;
}

int block_is_latex_line(sashidown_ctx_t *ctx, const char *input, size_t len,
                        size_t pos, size_t *content_start, size_t *content_end)
{
    size_t i = pos;
    while (i < len && (input[i] == ' ' || input[i] == '\t')) i++;
    if (i + 1 >= len || input[i] != '$' || input[i + 1] != '$') return 0;
    i += 2;
    *content_start = i;
    size_t le = block_line_end(ctx, input, len, pos);
    if (i + 1 < le && input[le - 2] == '$' && input[le - 1] == '$') {
        *content_end = le - 2;
        return 1;
    }
    return 0;
}

int block_try_setext_nested(sashidown_ctx_t *ctx, const char *input,
                            size_t len, size_t pos, size_t le,
                            size_t next_in, size_t stop, int is_final,
                            line_info_t *info, size_t *end_pos)
{
    if (pos == le || (pos + 1 == le && input[pos] == '\r'))
        return 0;

    /* Next line starts after the newline at `le` (line_end points at '\n'). */
    if (le >= len || input[le] != '\n')
        return is_final ? 0 : -1;

    size_t next = le + 1;
    if (next >= len)
        return is_final ? 0 : -1;
    if (next >= stop && !is_final)
        return -1;

    /* The underline is read from the frame's margin when the caller gives one:
     * the nested document's view of the line is what kappa would see, so
     * "  bar__" / "    -" under an item is a heading there.  A zero `next_in`
     * means "no frame", and the raw line start applies. */
    if (next_in == 0)
        next_in = next;

    /* Cheap reject before full underline scan. */
    size_t u = next_in;
    while (u < len && (input[u] == ' ' || input[u] == '\t'))
        u++;
    if (u >= len || (input[u] != '=' && input[u] != '-'))
        return 0;

    size_t nle = block_line_end(ctx, input, len, next);
    int level = 0;
    if (!block_is_setext_underline(input, next_in, nle, &level))
        return 0;

    info->kind = LK_HEADING;
    info->heading_level = level;
    info->content_start = pos;
    while (info->content_start < le &&
           (input[info->content_start] == ' ' || input[info->content_start] == '\t'))
        info->content_start++;
    info->content_end = le;
    while (info->content_end > info->content_start &&
           (input[info->content_end - 1] == ' ' ||
            input[info->content_end - 1] == '\t' ||
            input[info->content_end - 1] == '\r'))
        info->content_end--;
    info->fence_len = 0;
    info->fence_char = 0;
    info->info_start = 0;
    info->info_end = 0;
    info->task = 0;
    *end_pos = block_skip_line(ctx, input, len, next);
    return 1;
}

int block_try_setext(sashidown_ctx_t *ctx, const char *input, size_t len,
                     size_t pos, size_t le, size_t stop, int is_final,
                     line_info_t *info, size_t *end_pos)
{
    return block_try_setext_nested(ctx, input, len, pos, le, 0, stop, is_final,
                                   info, end_pos);
}

line_info_t block_classify_line_env(sashidown_ctx_t *ctx, const char *input,
                                    size_t len, size_t pos, size_t le,
                                    const block_env_t *env)
{
    line_info_t info = block_classify_line(ctx, input, len, pos, le);

    /* List-item continuation.  In CommonMark the *content* of an open list
     * item is a block container, so a following line belongs to the item
     * whenever it is not separated from the item by a blank line -- even if
     * its first byte is the marker character, which then renders as an
     * emphasis delimiter or as literal text rather than opening a new item:
     *
     *     * item one
     *     *cont line*
     *
     * kappa alone is a function of the line only, so it reports UL for the
     * second line (`*` + space-less text falls through to PARA, but `* x`
     * becomes UL and `* a *` becomes HR).  All of those split one list into
     * many, or turn item content into a stray paragraph, which is what real
     * bilingual documents hit constantly.  The open-list bit in `env` plus
     * the absence of an intervening blank line is all that is needed, so this
     * stays inside the one-line-lookahead class: no extra read, only state.
     *
     * The check is on the *first byte* of the line rather than on the kappa
     * verdict, because the interesting case is exactly the one kappa gets
     * wrong: `*cont line*` and `-1 to 5` are paragraph text to kappa, so
     * without this rule they close the list and reopen a paragraph.  A line
     * kappa *does* read as a list item (`* two`, `2024. 年`) is a genuine
     * sibling item in CommonMark as well, and keeps its own kind.  Structural
     * openers that start a new block too -- a heading ("- # Foo"), a fence
     * ("- ```"), a thematic break ("- ***") -- likewise keep their kind.
     *
     * `env->li_tight` carries "no blank line since the item marker", which is
     * what makes the preceding line-item's paragraph still open: after a blank
     * line the next marker line is a new item, not a continuation. */
    if (env && env->li_open && env->li_tight) {
        /* Inside an open item and still tight, a paragraph line is item
         * content, whether or not it starts with a marker byte: "- a" followed
         * by "  continuation" is one item in CommonMark, and an indented run
         * of prose is the commonest thing in real bilingual list items. */
        if (info.kind == LK_PARA) {
            /* An item with no text yet ("-" alone) is an open block
             * container without a paragraph, so CommonMark has nothing to
             * lazily continue: the next line is item content only when it is
             * indented to the content column.  "-" then "  foo" is
             * <li>foo</li>; "-" then " foo" is a new paragraph.  Once the item
             * has text, its paragraph takes unindented continuation lines
             * (lazy continuation), which is the common case. */
            if (env->li_has_text) {
                info.kind = LK_ITEM_CONT;
            } else {
                size_t i;
                size_t indent = block_indent_cols(input, pos, le, &i);
                if (indent >= env->li_indent) {
                    info.kind = LK_ITEM_CONT;
                    info.content_end
                        = block_text_end(input, info.content_start, le);
                }
            }
        } else if (info.kind == LK_UL || info.kind == LK_OL) {
            /* CommonMark: a marker indented to at least the open item's
             * content column continues that item (it would nest, which L0 does
             * not do, so it becomes item content), while a marker to the left
             * of that column is a sibling item.  This is what keeps
             * `- a` / `- b` siblings and stops `- a` / `    - b` from closing
             * the list. */
            size_t i;
            size_t indent = block_indent_cols(input, pos, le, &i);
            if (indent >= env->li_indent) {
                info.kind = LK_ITEM_CONT;
                /* Keep kappa's content start: the marker itself is dropped, so
                 * "- a" / "   - b" renders as "a" then "b", the flat reading
                 * of a nesting L0 does not model. */
                info.content_end = block_text_end(input, info.content_start, le);
            }
        }
    }

    /* A list may not interrupt a paragraph unless its first item is non-empty
     * and, for an ordered list, starts at 1:
     *
     *     a
     *     1. b        -> list
     *     a
     *     2. b        -> one paragraph
     *     a
     *     -           -> one paragraph (blank item)
     *
     * Both halves are decided from the line in hand plus the "a paragraph is
     * open" bit, so this stays inside T. */
    if (env && env->para && (info.kind == LK_UL || info.kind == LK_OL)) {
        uint8_t empty_item
            = (uint8_t)(block_text_end(input, info.content_start, le)
                        <= info.content_start);
        if (empty_item || (info.kind == LK_OL && info.ol_num != 1)) {
            size_t first = pos;
            block_indent_cols(input, pos, le, &first);
            info.kind = LK_PARA;
            info.content_start = first;
            info.content_end = block_text_end(input, first, le);
            info.hard_break
                = (uint8_t)block_line_hard_break(input, info.content_end, le);
            if (info.hard_break && block_line_hard_bs(input, info.content_end, le)) {
                info.hard_bs = 1;
                info.content_end--;
            }
            return info;
        }
    }

    /* A type-7 HTML block may not interrupt a paragraph: "Foo" followed by
     * "<a href=…>" is one paragraph in CommonMark, because the tag is also
     * valid inline HTML.  Types 1..6 can interrupt, which is why only type 7
     * is demoted here. */
    if (env && env->para && info.kind == LK_HTML_BLOCK && info.html_type == 7) {
        info.kind = LK_PARA;
        info.content_end = block_text_end(input, info.content_start, le);
        info.hard_break = (uint8_t)block_line_hard_break(input, info.content_end, le);
        if (info.hard_break && block_line_hard_bs(input, info.content_end, le)) {
            info.hard_bs = 1;
            info.content_end--;
        }
    }

    return info;
}

line_info_t block_classify_line_quote(sashidown_ctx_t *ctx, const char *input,
                                      size_t len, size_t pos, size_t le,
                                      const block_env_t *env)
{
    line_info_t info = block_classify_line_env(ctx, input, len, pos, le, env);

    /* Lazy block-quote continuation.  Inside an open quote whose last line was
     * paragraph text, CommonMark lets the next line continue that paragraph
     * even without the '>':
     *
     *     > foo
     *     bar
     *
     * The line has to be paragraph-class -- a heading, fence, list marker or
     * thematic break still ends the quote -- and it must not itself be blank,
     * because a blank line terminates the paragraph.  That is one line of
     * context (the quote and its last line kind), so it stays in T. */
    if (env && env->bq && env->bq_lazy && info.kind == LK_PARA) {
        info.kind = LK_BQ;
        /* The content col of the unmarked line is its first non-blank byte;
         * block_is_blockquote already points past "> ", so mirror that. */
        {
            size_t i;
            block_indent_cols(input, pos, le, &i);
            info.content_start = i;
        }
        /* Lazy continuation is paragraph text by definition: the line has no
         * '>' of its own, so none of its bytes can open a block inside the
         * quote twice.  "> foo" then "    - bar" is "foo\n- bar" in one
         * paragraph, not a list the quote never had. */
        info.bq_lazy_line = 1;
    }

    return info;
}

line_info_t block_classify_line(sashidown_ctx_t *ctx, const char *input, size_t len,
                                size_t pos, size_t le)
{
    line_info_t info;
    memset(&info, 0, sizeof(info));
    info.kind = LK_PARA;
    info.content_start = pos;
    info.content_end = le;
    info.ol_num = 1;

    if (pos == le || (pos + 1 == le && input[pos] == '\r')) {
        info.kind = LK_EMPTY;
        return info;
    }

    size_t i = 0;
    size_t indent = block_indent_cols(input, pos, le, &i);
    unsigned char first = (i < len) ? (unsigned char)input[i] : 0;

    /* Four or more columns of indent is an indented code block in CommonMark,
     * i.e. a block L0 does not have: the line stays a paragraph line, and the
     * indent is content.  Every block opener below therefore needs the indent
     * to be under four columns, which is why this is checked once here rather
     * than in each predicate. */
    int opener_ok = indent < 4;

    /* Thematic breaks only possible for - / * / _ lines. */
    if (opener_ok && (first == '*' || first == '-' || first == '_') &&
        block_is_thematic_break(input, pos, le)) {
        info.kind = LK_HR;
        return info;
    }

    /* HTML blocks come before the other openers: "<div>" is a block start even
     * though its first byte is not a block quote, list marker or heading.  A
     * type-7 block may not interrupt a paragraph, so the one-line check needs
     * the caller's context; block_classify_line_env applies that rule. */
    if (opener_ok && first == '<') {
        int ht = block_html_start(input, len, pos, le);
        if (ht) {
            info.kind = LK_HTML_BLOCK;
            info.html_type = ht;
            info.content_start = i;
            info.content_end = le;
            return info;
        }
    }

    switch (opener_ok ? first : 0) {
    case '#':
        info.heading_level = block_count_heading(input, len, i, &info.content_start);
        if (info.heading_level > 0) {
            info.kind = LK_HEADING;
            /* Closing sequence: a run of '#' that is the whole remainder of
             * the line is decoration, not content ("## foo ##").  A run
             * followed by anything else ("### foo ###b") is literal. */
            info.content_end = block_strip_atx_closing(input, info.content_start,
                                                       le);
            return info;
        }
        break;
    case '`':
    case '~':
        if (block_is_fence(input, len, pos, &info.fence_len, &info.fence_char)) {
            info.kind = LK_FENCE;
            block_fence_info_range(input, len, pos, info.fence_len, info.fence_char,
                                   &info.info_start, &info.info_end);
            return info;
        }
        break;
    case '>':
        if (block_is_blockquote(input, len, pos, &info.content_start)) {
            info.kind = LK_BQ;
            return info;
        }
        break;
    case '-': case '*': case '+':
        if (block_is_ul(input, len, pos, &info.content_start,
                        &info.ul_marker)) {
            info.kind = LK_UL;
            size_t text = info.content_start;
            int task = 0;
            if (block_parse_task_marker(input, le, info.content_start, &task, &text)) {
                info.task = task;
                info.content_start = text;
            }
            return info;
        }
        break;
    case '0': case '1': case '2': case '3': case '4':
    case '5': case '6': case '7': case '8': case '9':
    {
        int ol_num = 0;
        char ol_delim = '.';
        if (block_is_ol(input, len, pos, &info.content_start, &ol_num, &ol_delim)) {
            info.kind = LK_OL;
            info.ol_num = ol_num;
            info.ol_delim = ol_delim;
            return info;
        }
        break;
    }
    case '$':
    {
        size_t cs, ce;
        if (i + 1 < len && input[i] == '$' && input[i + 1] == '$') {
            if (i == pos) {
                info.kind = LK_LATEX_BLOCK;
                return info;
            }
            if (block_is_latex_line(ctx, input, len, pos, &cs, &ce)) {
                info.kind = LK_LATEX_LINE;
                info.content_start = cs;
                info.content_end = ce;
                return info;
            }
        }
        break;
    }
    default:
        break;
    }

    info.kind = LK_PARA;
    /* A paragraph line's text runs from the first non-blank column to the last
     * non-blank byte: CommonMark strips the leading indent and the trailing
     * whitespace run from every line, and the stripped run is what decides a
     * hard break.  Both readings live in block_scan.h so that the three
     * renderers share them. */
    info.content_start = i;
    info.content_end = block_text_end(input, i, le);
    if (info.content_end == i) {
        /* Nothing but blanks: a blank line to CommonMark, whatever it was
         * classified as above. */
        info.kind = LK_EMPTY;
        return info;
    }
    info.hard_break = (uint8_t)block_line_hard_break(input, info.content_end, le);
    /* The backslash that *makes* a hard break is consumed by it -- but only
     * once a line follows to break to, which the renderer decides: hard_bs
     * records that the consumed byte was a backslash, so it can be put back.
     *
     * The test counts the trailing backslash run instead of looking at one
     * byte: "a\\\\  " ends in a backslash but breaks on its two trailing
     * spaces, so no byte is consumed and none may be put back. */
    if (info.hard_break && block_line_hard_bs(input, info.content_end, le)) {
        info.hard_bs = 1;
        info.content_end--;
    }
    return info;
}
