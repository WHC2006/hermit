/* HTML blocks: CommonMark's seven start conditions and their end conditions.
 *
 * These are the "block-level raw HTML" rules: every start condition is decided
 * from the first line, and every end condition is a terminator string inside
 * the current line or a blank line, so the open/close decision never reaches
 * further than the bytes already received -- which is why they cost the
 * machine one line of lookahead, not an unbounded one.  Keeping them in a
 * separate translation unit that both the classifier and the renderer call is
 * what keeps Contract 1 (engine == spec/l0_ref.py) a statement about one rule
 * set.
 *
 * Types 1..6 may interrupt a paragraph; type 7 may not, which is why the
 * caller decides whether the line starts a block rather than this predicate.
 */
#include "block_scan.h"
#include <string.h>

/* Does `line[0..n)` contain `needle`, matched case-insensitively? */
static int line_has_ci(const char *line, size_t n, const char *needle)
{
    size_t m = strlen(needle);
    if (m == 0 || n < m)
        return 0;
    for (size_t i = 0; i + m <= n; i++) {
        size_t k = 0;
        while (k < m) {
            char a = line[i + k], b = needle[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b)
                break;
            k++;
        }
        if (k == m)
            return 1;
    }
    return 0;
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'
           || c == '\v';
}

/* Skip a tag name: letters, digits, '-' and '_' (CommonMark's alphabet). */
static size_t skip_name(const char *s, size_t i, size_t n)
{
    while (i < n) {
        char c = s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                 || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok)
            break;
        i++;
    }
    return i;
}

/* The block-level tag names of CommonMark's type-6 list. */
static const char *const HTML_BLOCK_TAGS[] = {
    "address", "article", "aside", "base", "basefont", "blockquote", "body",
    "caption", "center", "col", "colgroup", "dd", "details", "dialog", "dir",
    "div", "dl", "dt", "fieldset", "figcaption", "figure", "footer", "form",
    "frame", "frameset", "h1", "h2", "h3", "h4", "h5", "h6", "head", "header",
    "hr", "html", "iframe", "legend", "li", "link", "main", "menu", "menuitem",
    "nav", "noframes", "ol", "optgroup", "option", "p", "param", "section",
    "source", "summary", "table", "tbody", "td", "tfoot", "th", "thead",
    "title", "tr", "track", "ul",
    NULL
};

static int is_block_tag(const char *name, size_t n)
{
    for (size_t i = 0; HTML_BLOCK_TAGS[i]; i++) {
        const char *t = HTML_BLOCK_TAGS[i];
        size_t m = strlen(t);
        size_t k = 0;
        if (m != n)
            continue;
        /* Tag names are matched case-insensitively, the way CommonMark and
         * the reference implementation do: "<Ul" starts a type-6 block just
         * as "<ul" does, though the tag is incomplete on the line. */
        while (k < n) {
            char c = name[k];
            if (c >= 'A' && c <= 'Z')
                c = (char)(c - 'A' + 'a');
            if (c != t[k])
                break;
            k++;
        }
        if (k == n)
            return 1;
    }
    return 0;
}

/* Is a tag name followed by a delimiter that ends it -- a space, tab, end of
 * line, '>' or "/>"?  That is what makes "<div>" a start and "<divine>" not. */
static int name_ends(const char *s, size_t p, size_t n)
{
    if (p >= n)
        return 1; /* end of line */
    if (s[p] == '>' || s[p] == ' ' || s[p] == '\t')
        return 1;
    if (s[p] == '/' && p + 1 < n && s[p + 1] == '>')
        return 1;
    return 0;
}

/* Parse a tag at s[i] == '<': '<' '/'? name (attribute)* space* '/'? '>'.
 * Returns the index past '>', or 0 when the text is not a complete tag on
 * this line.  Type 7 needs the whole tag; types 1 and 6 only the name. */
static size_t parse_tag(const char *s, size_t n)
{
    size_t p = 1;
    if (p < n && s[p] == '/')
        p++;
    if (p >= n)
        return 0;
    char c = s[p];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
        return 0;
    p = skip_name(s, p, n);

    for (;;) {
        size_t ws = p;
        while (ws < n && is_space(s[ws]))
            ws++;
        if (ws >= n)
            return 0;
        if (s[ws] == '>')
            return ws + 1;
        if (s[ws] == '/' && ws + 1 < n && s[ws + 1] == '>')
            return ws + 2;
        if (ws == p)
            return 0; /* attributes are separated by whitespace */
        /* attribute name */
        size_t an = ws;
        while (an < n && s[an] != '=' && s[an] != '>' && s[an] != '/'
               && !is_space(s[an]))
            an++;
        if (an == ws)
            return 0;
        p = an;
        size_t eq = p;
        while (eq < n && is_space(s[eq]))
            eq++;
        if (eq < n && s[eq] == '=') {
            size_t v = eq + 1;
            while (v < n && is_space(s[v]))
                v++;
            if (v >= n)
                return 0;
            char q = s[v];
            if (q == '"' || q == '\'') {
                size_t e = v + 1;
                while (e < n && s[e] != q)
                    e++;
                if (e >= n)
                    return 0;
                p = e + 1;
            } else {
                size_t e = v;
                while (e < n && !is_space(s[e]) && s[e] != '"' && s[e] != '\''
                       && s[e] != '=' && s[e] != '<' && s[e] != '>'
                       && s[e] != '`')
                    e++;
                if (e == v)
                    return 0;
                p = e;
            }
        }
    }
}

/* Type 7: a complete open tag or closing tag, then only whitespace and an
 * optional "<!-- -->" comment. */
static int is_type7(const char *s, size_t n)
{
    size_t end = parse_tag(s, n);
    if (!end)
        return 0;
    size_t k = end;
    while (k < n && is_space(s[k]))
        k++;
    if (k >= n)
        return 1;
    if (n - k >= 5 && memcmp(s + k, "<!--", 4) == 0) {
        for (size_t j = k + 4; j + 3 <= n; j++)
            if (memcmp(s + j, "-->", 3) == 0) {
                size_t t = j + 3;
                while (t < n && is_space(s[t]))
                    t++;
                return t >= n;
            }
    }
    return 0;
}

/* Length of an inline raw-HTML construct at `s[0] == '<'`, or 0.
 *
 * CommonMark's raw-inline rules: an open tag, a closing tag, a comment, a
 * processing instruction, a declaration or a CDATA section, emitted verbatim.
 * The construct must lie entirely inside `n` bytes -- i.e. inside the line the
 * renderer already holds -- because a tag that continues on the next line
 * would make the emission depend on bytes not yet received; that is the
 * unbounded-lag case the dialect excludes and this function refuses. */
size_t block_inline_html(const char *s, size_t n)
{
    if (n < 3 || s[0] != '<')
        return 0;

    /* <!-- … --> */
    if (n >= 4 && memcmp(s, "<!--", 4) == 0) {
        for (size_t i = 4; i + 3 <= n; i++)
            if (memcmp(s + i, "-->", 3) == 0)
                return i + 3;
        return 0;
    }
    /* <? … ?> */
    if (n >= 2 && s[1] == '?') {
        for (size_t i = 2; i + 2 <= n; i++)
            if (s[i] == '?' && s[i + 1] == '>')
                return i + 2;
        return 0;
    }
    /* <![CDATA[ … ]]> */
    if (n >= 9 && memcmp(s, "<![CDATA[", 9) == 0) {
        for (size_t i = 9; i + 3 <= n; i++)
            if (memcmp(s + i, "]]>", 3) == 0)
                return i + 3;
        return 0;
    }
    /* <!LETTER … > */
    if (n >= 3 && s[1] == '!'
        && ((s[2] >= 'A' && s[2] <= 'Z') || (s[2] >= 'a' && s[2] <= 'z'))) {
        for (size_t i = 3; i < n; i++)
            if (s[i] == '>')
                return i + 1;
        return 0;
    }
    /* Open or closing tag. */
    return parse_tag(s, n);
}

int block_html_start(const char *input, size_t len, size_t pos, size_t le)
{
    size_t i;
    (void)len;
    if (block_indent_cols(input, pos, le, &i) >= 4)
        return 0;
    if (i >= le || input[i] != '<')
        return 0;

    size_t n = le - i;
    const char *s = input + i;

    /* Type 2: <!-- … -->. */
    if (n >= 4 && memcmp(s, "<!--", 4) == 0)
        return 2;
    /* Type 3: <? … ?>. */
    if (n >= 2 && s[1] == '?')
        return 3;
    /* Type 5: <![CDATA[ … ]]>. */
    if (n >= 9 && memcmp(s, "<![CDATA[", 9) == 0)
        return 5;

    /* Type 1: <script, <pre, <style, <textarea, case-insensitive, followed by
     * whitespace, '>', "/>" or end of line. */
    {
        static const char *const RAW[] = {"script", "pre", "style", "textarea", NULL};
        size_t p = skip_name(s, 1, n);
        size_t nl = p - 1;
        for (size_t t = 0; RAW[t]; t++) {
            size_t m = strlen(RAW[t]);
            if (m != nl)
                continue;
            size_t k = 0;
            while (k < m) {
                char a = s[1 + k], b = RAW[t][k];
                if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
                if (a != b)
                    break;
                k++;
            }
            if (k == m && name_ends(s, p, n))
                return 1;
        }
    }

    /* Type 4: <! followed by an ASCII letter (a declaration other than
     * CDATA, e.g. <!DOCTYPE html>). */
    if (n >= 3 && s[1] == '!'
        && ((s[2] >= 'A' && s[2] <= 'Z') || (s[2] >= 'a' && s[2] <= 'z')))
        return 4;

    /* Type 6: '<' or '</' then one of the block tag names, then a delimiter.
     * The tag need not be complete on the line ("<table><tr><td>" starts a
     * block just as "<table>" does). */
    {
        size_t p = 1;
        if (p < n && s[p] == '/')
            p++;
        size_t ns = p;
        p = skip_name(s, p, n);
        if (p > ns && name_ends(s, p, n) && is_block_tag(s + ns, p - ns))
            return 6;
    }

    /* Type 7: any other complete tag on the line. */
    return is_type7(s, n) ? 7 : 0;
}

int block_html_end(int type, const char *line, size_t n)
{
    switch (type) {
    case 1:
        return line_has_ci(line, n, "</script>")
               || line_has_ci(line, n, "</pre>")
               || line_has_ci(line, n, "</style>")
               || line_has_ci(line, n, "</textarea>");
    case 2:
        return line_has_ci(line, n, "-->");
    case 3:
        return line_has_ci(line, n, "?>");
    case 4:
        return line_has_ci(line, n, ">");
    case 5:
        return line_has_ci(line, n, "]]>");
    default:
        /* Types 6 and 7 end at the first blank line. */
        for (size_t i = 0; i < n; i++)
            if (line[i] != ' ' && line[i] != '\t' && line[i] != '\r')
                return 0;
        return 1;
    }
}
