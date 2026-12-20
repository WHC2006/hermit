#include "cst_textsel.h"

#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c);   \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static char got[512];

static const char *slice(const char *line, int indent, int c1, int c2,
                         int trim) {
  cst_selbuf_t b = {0};
  CHECK(cst_textsel_append(&b, line, indent, c1, c2, trim) == 0);
  snprintf(got, sizeof(got), "%s", b.s ? b.s : "");
  cst_selbuf_free(&b);
  return got;
}

static void test_ascii(void) {
  CHECK(strcmp(slice("hello world", 0, 0, 4, 1), "hello") == 0);
  CHECK(strcmp(slice("hello world", 0, 6, -1, 1), "world") == 0);
  CHECK(strcmp(slice("hello world", 0, 3, 7, 1), "lo wo") == 0);
  /* indent: columns before the content are blank */
  CHECK(strcmp(slice("abc", 2, 0, 2, 1), "a") == 0);
  CHECK(strcmp(slice("abc", 2, 0, 1, 1), "") == 0);
  /* trailing spaces */
  CHECK(strcmp(slice("ab   ", 0, 0, -1, 1), "ab") == 0);
  CHECK(strcmp(slice("ab   ", 0, 0, -1, 0), "ab   ") == 0);
  /* beyond the end of the content */
  CHECK(strcmp(slice("ab", 0, 5, 9, 1), "") == 0);
}

static void test_ansi(void) {
  const char *s = "\033[1;31mred\033[0m and \033[32mgreen\033[0m";
  CHECK(strcmp(slice(s, 0, 0, -1, 1), "red and green") == 0);
  CHECK(strcmp(slice(s, 0, 4, 6, 1), "and") == 0);
  CHECK(strcmp(slice(s, 0, 8, 12, 1), "green") == 0);
  int c1, c2;
  cst_textsel_word(s, 0, 10, &c1, &c2);
  CHECK(c1 == 8 && c2 == 12);
}

static void test_words(void) {
  const char *s = "  open src/tui.c:42 now";
  int c1, c2;
  cst_textsel_word(s, 0, 9, &c1, &c2);
  CHECK(c1 == 7 && c2 == 18);
  CHECK(strcmp(slice(s, 0, c1, c2, 1), "src/tui.c:42") == 0);
  cst_textsel_word(s, 0, 6, &c1, &c2); /* on a space */
  CHECK(c1 == 6 && c2 == 6);
  cst_textsel_word(s, 0, 40, &c1, &c2); /* past the end */
  CHECK(c1 == 40 && c2 == 40);
  cst_textsel_word(s, 1, 3, &c1, &c2); /* indent shifts columns */
  CHECK(c1 == 3 && c2 == 6);
}

static void test_tabs(void) {
  char *p = NULL;
  /* "a" is at column 0, so the tab lands on column 8: 7 spaces. */
  CHECK(cst_tabs_to_spaces_from("a\tb", 3, 0, &p) == 0);
  CHECK(p && strcmp(p, "a       b") == 0);
  free(p);
  p = NULL;
  /* Starting mid-line: column 3 means the tab only advances 5 columns. */
  CHECK(cst_tabs_to_spaces_from("\tx", 2, 3, &p) == 0);
  CHECK(p && strcmp(p, "     x") == 0);
  free(p);
  p = NULL;
  /* A newline resets the column, CR is dropped, escapes are not columns. */
  CHECK(cst_tabs_to_spaces_from("ab\r\n\tx", 6, 5, &p) == 0);
  CHECK(p && strcmp(p, "ab\n        x") == 0);
  free(p);
  p = NULL;
  CHECK(cst_tabs_to_spaces_from("\033[31m\tx", 7, 0, &p) == 0);
  CHECK(p && strcmp(p, "\033[31m        x") == 0);
  free(p);
  p = NULL;
  CHECK(cst_tabs_to_spaces_from("", 0, 0, &p) == 0 && p == NULL);
  CHECK(cst_tabs_to_spaces_from("plain", 5, 0, &p) == 0);
  CHECK(p && strcmp(p, "plain") == 0);
  free(p);
}

static void test_wide(void) {
  /* 中文 occupies columns 0-1 and 2-3 */
  const char *s = "中文 ok";
  CHECK(strcmp(slice(s, 0, 1, 1, 1), "中") == 0);
  CHECK(strcmp(slice(s, 0, 1, 2, 1), "中文") == 0);
  CHECK(strcmp(slice(s, 0, 3, 6, 1), "文 ok") == 0);
  int c1, c2;
  cst_textsel_word(s, 0, 3, &c1, &c2);
  CHECK(c1 == 0 && c2 == 3);
  cst_textsel_word("「x」", 0, 1, &c1, &c2); /* wide punctuation */
  CHECK(c1 == 0 && c2 == 1);
  /* highlight edges never split a wide character */
  c1 = 1, c2 = 2;
  cst_textsel_snap(s, 0, &c1, &c2);
  CHECK(c1 == 0 && c2 == 3);
  c1 = 2, c2 = 5;
  cst_textsel_snap(s, 0, &c1, &c2);
  CHECK(c1 == 2 && c2 == 5);
  c1 = 3, c2 = -1;
  cst_textsel_snap(s, 1, &c1, &c2); /* indent 1: 中 at 1-2, 文 at 3-4 */
  CHECK(c1 == 3 && c2 == -1);
  c1 = 4, c2 = 1;
  cst_textsel_snap(s, 1, &c1, &c2);
  CHECK(c1 == 3 && c2 == 2);
  /* emoji is two columns wide too */
  CHECK(cst_wcwidth(L'\U0001F600') == 2);
  CHECK(strcmp(slice("\U0001F600x", 0, 0, 1, 1), "\U0001F600") == 0);
  CHECK(strcmp(slice("\U0001F600x", 0, 2, 2, 1), "x") == 0);
  /* joiners and variation selectors take no column */
  CHECK(cst_wcwidth(L'\u200D') == 0);
  CHECK(cst_wcwidth(L'\uFE0F') == 0);
}

static void test_clean_paste(void) {
  /* controls are not editable; print, combining and zero-width marks are */
  CHECK(!cst_editable_cp(0x1b));
  CHECK(!cst_editable_cp(0x01));
  CHECK(!cst_editable_cp(0x7f));
  CHECK(!cst_editable_cp(0x85));
  CHECK(!cst_editable_cp(0));
  CHECK(cst_editable_cp('A'));
  CHECK(cst_editable_cp(0x4e2d)); /* 中 */
  CHECK(cst_editable_cp(0x200d)); /* ZWJ */
  CHECK(cst_editable_cp(0xfe0f)); /* VS16 */
  CHECK(cst_editable_cp(0x1f3fb)); /* skin-tone modifier */
  CHECK(cst_editable_cp(0x1f600)); /* emoji */

  char out[256];
  int tr = 9;
  const char *src = "a\r\nb\tc\x1b[31m";
  size_t n = cst_clean_paste_text(src, strlen(src), 0, out, sizeof(out), &tr);
  CHECK(n == strlen("a\nb    c[31m") && strcmp(out, "a\nb    c[31m") == 0);
  CHECK(tr == 0);
  n = cst_clean_paste_text(src, strlen(src), 1, out, sizeof(out), &tr);
  CHECK(n == strlen("a b c[31m") && strcmp(out, "a b c[31m") == 0);

  /* an emoji ZWJ sequence and a VS16 heart survive intact */
  const char *emoji = "ok \xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D"
                      "\xF0\x9F\x91\xA7\xE2\x9D\xA4\xEF\xB8\x8F!";
  n = cst_clean_paste_text(emoji, strlen(emoji), 0, out, sizeof(out), &tr);
  CHECK(n == strlen(emoji) && strcmp(out, emoji) == 0);
  /* invalid UTF-8 and C1 control bytes are dropped */
  const char bad[] = "x\xff\xc2\x85y\x01z";
  n = cst_clean_paste_text(bad, sizeof(bad) - 1, 0, out, sizeof(out), &tr);
  CHECK(n == 3 && strcmp(out, "xyz") == 0);
  /* truncation is reported, not silent */
  n = cst_clean_paste_text("abcdef", 6, 0, out, 4, &tr);
  CHECK(n == 3 && strcmp(out, "abc") == 0 && tr == 1);
}

static void test_join(void) {
  cst_selbuf_t b = {0};
  CHECK(cst_textsel_append(&b, "first line  ", 0, 6, -1, 1) == 0);
  CHECK(cst_selbuf_putc(&b, '\n') == 0);
  CHECK(cst_textsel_append(&b, "second", 2, 0, 4, 1) == 0);
  CHECK(strcmp(b.s, "line\nsec") == 0);
  cst_selbuf_free(&b);
  CHECK(b.s == NULL && b.n == 0);
}

/* Outside a UTF-8 locale libc answers -1 for every non-ASCII character; the
 * East-Asian table has to take over, or 中 is measured one column wide and the
 * line overruns the panel. */
static void test_c_locale_width(void) {
  char saved[64];
  const char *cur = setlocale(LC_CTYPE, NULL);
  snprintf(saved, sizeof(saved), "%s", cur ? cur : "");
  if (!setlocale(LC_CTYPE, "C")) {
    printf("test_textsel: no C locale, width fallback skipped\n");
    return;
  }
  CHECK(cst_wcwidth(L'\u4E2D') == 2);  /* 中 */
  CHECK(cst_wcwidth(L'\uAC00') == 2);  /* 가 */
  CHECK(cst_wcwidth(L'\u2503') == 1);  /* ┃ stays narrow */
  CHECK(cst_wcwidth(L'\u2764') == 2);  /* ❤ emoji block is wide */
  CHECK(cst_wcwidth(L'\uFE0F') == 0);  /* variation selector */
  CHECK(cst_wcwidth(L'A') == 1);
  CHECK(cst_utf8_width(L'\u4E2D') == 2);
  if (saved[0])
    setlocale(LC_CTYPE, saved);
}

int main(void) {
  test_ascii();
  test_ansi();
  test_words();
  test_tabs();
  if (setlocale(LC_CTYPE, "C.UTF-8") || setlocale(LC_CTYPE, "en_US.UTF-8"))
    test_wide();
  else
    printf("test_textsel: no UTF-8 locale, wide-character checks skipped\n");
  test_clean_paste();
  test_join();
  test_c_locale_width();
  printf("test_textsel: ok\n");
  return 0;
}
