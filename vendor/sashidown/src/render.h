#ifndef MD_RENDER_H
#define MD_RENDER_H

#include "sashidown.h"
#include <stddef.h>
#include <stdint.h>

/* Deepest container nesting the machine models.  A bound, not a function of
 * the document: it is part of the finite control state, so lag stays inside
 * Theorem 1's two lines.  Deeper nesting renders flat, as L0 did before. */
#define MAX_NEST_DEPTH 8

typedef enum {
    LK_EMPTY,
    LK_FENCE,
    LK_HEADING,
    LK_HR,
    LK_BQ,
    LK_UL,
    LK_OL,
    LK_LATEX_LINE,
    LK_LATEX_BLOCK,
    LK_PARA,
    /* A continuation line inside an already-open list item: the line begins
     * with the marker character, but no blank line separated it from the
     * previous item line, so CommonMark keeps it inside the item.  Emitted as
     * a newline inside the open <li> rather than opening a new list. */
    LK_ITEM_CONT,
    /* A CommonMark HTML block start condition (1..7).  The line and every
     * following line up to the type's end condition is raw HTML, copied
     * verbatim rather than escaped. */
    LK_HTML_BLOCK,
} line_kind_t;

typedef struct {
    line_kind_t kind;
    size_t      content_start;
    size_t      content_end;
    int         heading_level;
    int         fence_len;
    char        fence_char;   /* '`' or '~' */
    size_t      info_start;   /* fence info string */
    size_t      info_end;
    int         task;         /* 0=none, 1=unchecked, 2=checked */
    int         ol_num;       /* 'ol' start number (1 when unspecified) */
    char        ol_delim;     /* '.' or ')' -- a different delimiter starts a
                               * new list even when the marker fits the open
                               * one */
    char        ul_marker;    /* '-', '*' or '+' -- CommonMark starts a new
                               * list when the bullet character changes, just
                               * as it does for the ordered delimiter */
    /* Paragraph-like lines: content_start/content_end delimit the text with the
     * leading indent and the trailing whitespace run removed (CommonMark strips
     * both from every line), and hard_break says whether that run was a hard
     * line break ("two or more spaces" or a trailing backslash) *and* a next
     * line exists -- at EOF there is nothing to break to. */
    uint8_t     hard_break;
    /* The hard break was made by a trailing backslash rather than by two
     * spaces.  The backslash is consumed only when a line follows to break to,
     * so a renderer that defers the break must also defer this bit: at the end
     * of the block the backslash is literal text and goes out as "\\". */
    uint8_t     hard_bs;
    /* For LK_HTML_BLOCK: CommonMark's start-condition type, 1..7.  The type
     * selects the end condition, so the renderer keeps it across lines. */
    int         html_type;
    /* For LK_BQ: the line carries no '>' and belongs to the open quote only
     * as a lazy continuation.  Such a line is paragraph text by definition --
     * it may not open a block -- so the renderer must not re-classify it. */
    uint8_t     bq_lazy_line;
} line_info_t;

/*
 * [CST State Q] — open-block environment registers (finite CST state).
 * Tracks which block containers are currently open so the transducer can
 * emit close tags without an AST. Constant size; independent of |B|.
 */
typedef struct {
    uint8_t ul;
    uint8_t ol;
    uint8_t bq;
    uint8_t para;
    /* An <li> has been opened and not yet closed.  The close is deferred by
     * one line so that a continuation line (LK_ITEM_CONT) lands inside the
     * item instead of after a premature </li>.  Still one-line lookahead: the
     * bytes already emitted for the item are never retracted. */
    uint8_t li_open;
    /* The open item was continued by the line just emitted, i.e. no blank
     * line separates that line from the item marker.  A continuation line
     * (LK_ITEM_CONT) is only possible while this holds: a blank line ends
     * the item's paragraph, so the next marker line is a new item. */
    uint8_t li_tight;
    /* The open item's last line ended with a hard break, as a two-value
     * code: 1 for two spaces, 2 for a backslash.  The <br /> is emitted by the
     * next line of the item, so a break with no line after it (a sibling item,
     * the list end, end of input) is dropped -- and for the backslash form the
     * backslash itself goes out as literal text. */
    uint8_t li_hard_break;
    /* Content column of the open item's marker ("- " is 2, "1. " is 3): a
     * marker indented to at least this column continues the item, a marker to
     * its left is a sibling.  That is CommonMark's rule, and it is what keeps
     * `- a` / ` - b` (siblings) apart from `- a` / `   - b` (nested). */
    uint8_t li_indent;
    /* A quote paragraph is open (`> foo` not yet followed by a blank or by a
     * line that leaves the quote).  Consecutive quote lines are one paragraph
     * in CommonMark, so the close is deferred exactly as it is for <li>. */
    uint8_t bq_para;
    /* The quote's paragraph can still absorb one *unmarked* line: CommonMark's
     * lazy continuation.  It holds while the last line inside the quote was
     * paragraph text, and is cleared by blank lines and by any block opener. */
    uint8_t bq_lazy;
    /* The last quote line ended with a hard break, coded as for li_hard_break:
     * 1 spaces, 2 backslash.  The <br /> it implies is emitted by the *next*
     * quote line, so a break followed by no line (end of quote, end of input)
     * is dropped -- and a backslash break leaves its backslash literal. */
    uint8_t bq_hard_break;
    /* The open item has emitted text.  An empty item ("-" alone) has none, so
     * its first continuation line is the item's content and is not preceded by
     * a soft line break. */
    uint8_t li_has_text;
    /* An HTML block is open, of CommonMark's start-condition type 1..7.  The
     * type selects the end condition, so it is part of the state; 0 means no
     * block is open. */
    uint8_t html_block;
    /* Delimiter of the open ordered list ('.' or ')').  A line using the other
     * one starts a new list, as CommonMark's marker-change rule says. */
    char ol_delim;
    /* Bullet character of the open unordered list ('-', '*' or '+').  A
     * sibling item that switches the character starts a new list. */
    char ul_marker;
    /* Bounded nesting: an item may contain a container of its own ("- a" then
     * "  - b"), and that container another, up to MAX_NEST_DEPTH.  Each frame
     * saves the flat registers of the container it interrupts, so control is
     * still finite -- the stack is a constant-size array and the bound is part
     * of the state, not a function of |B|.  The nested lines are dedented by
     * the frame's column, which is what lets the same block loop render them.
     */
    struct block_nest {
        uint8_t ul, ol, bq, para;
        uint8_t li_open, li_tight, li_hard_break, li_has_text;
        uint8_t li_indent;
        uint8_t bq_para, bq_lazy, bq_hard_break;
        char    ol_delim, ul_marker;
        /* How to reach the nested document from a source line: skip
         * `nest_off` bytes (a list item's padding, or one "> ") and require
         * the line to still sit at `nest_cols` columns in.  `nest_quote`
         * selects the container's end rule: a list frame keeps going while
         * the line is indented far enough, a quote frame while it carries a
         * '>' or is a lazy paragraph line, and a blank line ends both. */
        size_t  nest_off;
        /* The line that opened the frame, and the byte on it where the nested
         * document starts.  A frame pushed from an item's *own* first line
         * ("- - foo") has no column margin to strip there -- the text it must
         * see begins after the marker -- so that one line is reached by byte
         * offset instead.  Zero `nest_first` means every line of the run is a
         * plain column strip, which is the multi-line case. */
        size_t  nest_fline, nest_first;
        uint8_t nest_cols;
        uint8_t nest_quote;
        /* A nested quote with no quote open outside it needs its own
         * <blockquote> wrapper, which the frame closes when it ends. */
        uint8_t nest_wrap;
        /* Does this container currently hold an open paragraph?  A lazy
         * continuation is possible only while it does, and the same bit is
         * what the reference implementation computes as `opened`. */
        uint8_t nest_open;
    } nest[MAX_NEST_DEPTH];
    uint8_t nest_depth;
    /* Column of the innermost frame's margin, in *source* columns: the sum of
     * every list frame's strip.  A frame pushed from inside another records
     * this value plus its own margin, because an item's indent is measured
     * from the nested document's edge, not from the line start. */
    uint8_t nest_abs;
    /* The byte on the current source line the nested document has not
     * consumed yet.  Zero at a line start; after a block closes mid-line (a
     * "$$" pair, a marker inside the remainder) it is the byte the next frame
     * is read from.  Without it a container marker in a line's remainder is
     * re-read on the same bytes, one frame per byte, until the depth bound. */
    size_t nest_cur;
} block_env_t;

/*
 * [CST State Q] — full confirmation-state transducer state.
 * Holds block_env plus soft-window / delayed-commit registers (fence,
 * LaTeX, pending line, table gate). Maps to CST state Q in the paper:
 * Scan(B[0..stop)) advances Q and emits only confirmed Y.
 */
typedef struct {
    block_env_t block; /* [CST State Q] nested open-block bits */
    int         pending_valid;
    size_t      pending_pos;
    size_t      pending_le;
    line_info_t pending_li;
    int         in_fence;
    int         fence_len;
    char        fence_char;
    size_t      fence_info_start;
    size_t      fence_info_end;
    int         in_latex_block;
    size_t      latex_start;
    /* Start of the source line the open math block's first "$$" sits on.  A
     * formula that closes on that same line leaves no paragraph open behind
     * it, one that closes later does; asking the question against the bytes
     * this *call* started at would answer 0 whenever a soft stop happened to
     * fall between the "$$" and the formula's end, so the opener's line is
     * recorded once, when the block opens. */
    size_t      latex_open_line;
    /* The open paragraph's last line ended with a hard break, coded 0 none,
     * 1 two spaces, 2 backslash.  The break is emitted by the next line, so
     * one that no line follows is dropped. */
    uint8_t     para_hard_break;
    /* 1 when that break was the backslash form: the byte is consumed only if a
     * line follows, so where the paragraph ends instead it stays literal. */
    uint8_t     para_hard_bs;
    /* Streaming table (scheme C): after header+sep committed, body rows
     * emit immediately; close on empty / non-pipe / final. */
    int         in_table;
    int         table_cols;
    /* Inline emphasis/code spans an open <p> across soft line breaks. */
    uint8_t     inline_bold;
    uint8_t     inline_italic;
    uint8_t     inline_code;
    uint8_t     inline_latex;
    uint8_t     inline_strike;
    /* The same five bits for an open *quote* paragraph.  A span opened on one
     * "> " line closes on a later one, exactly as it does across plain
     * paragraph lines, so the quote paragraph needs a spanning register -- and
     * it cannot be `inline_*` above, because a quote opener closes a plain
     * paragraph and a quote paragraph in the same step, so the two can be open
     * at once. */
    uint8_t     bq_inline_bold;
    uint8_t     bq_inline_italic;
    uint8_t     bq_inline_code;
    uint8_t     bq_inline_latex;
    uint8_t     bq_inline_strike;
    /* Which of the two emphasis spans is the inner one while both are open
     * (1 = the em was opened second).  See inline_state_t in render.c. */
    uint8_t     inline_order;
    uint8_t     bq_inline_order;
} sashidown_render_state_t;

void sashidown_render_state_init(sashidown_render_state_t *state);

/* Render input[start..stop) or full len when is_final. Updates *pos_io. */
int sashidown_render_incremental(
    sashidown_ctx_t *restrict ctx,
    sashidown_render_state_t *restrict state,
    const char *restrict input, size_t len,
    size_t *pos_io,
    size_t stop,
    int is_final);

int sashidown_render(sashidown_ctx_t *ctx, const char *input, size_t len);

#endif /* MD_RENDER_H */
