#include "cst_slash_rule.h"
#include "os_compat.h"

#include <stdio.h>
#include <string.h>

static int nfail;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

int main(void) {
  /* real command shapes, including unknown ones that should reach the
   * "Unknown command" hint */
  EXPECT(cst_line_is_slash_command("/help"), "/help is a command");
  EXPECT(cst_line_is_slash_command("/he"), "prefix is a command");
  EXPECT(cst_line_is_slash_command("/unknown"), "unknown word is a command");
  EXPECT(cst_line_is_slash_command("/foo bar"), "command with argument");
  EXPECT(cst_line_is_slash_command("/foo-bar_2"), "command punctuation");

  /* absolute paths are never commands */
  EXPECT(!cst_line_is_slash_command("/tmp/a.png"), "nested path is not");
  EXPECT(!cst_line_is_slash_command("/home/u/a.txt"), "home path is not");
  EXPECT(!cst_line_is_slash_command("/home/u/my shot.png"),
         "path with spaces is not");
  EXPECT(!cst_line_is_slash_command("/"), "bare slash is not");
  EXPECT(!cst_line_is_slash_command("hello /help"), "mid-line slash is not");
  EXPECT(!cst_line_is_slash_command(""), "empty is not");

  /* an existing file/dir under / is a path, not a command name */
  os_stat_t st;
  if (os_stat("/tmp", &st) == 0) {
    EXPECT(!cst_line_is_slash_command("/tmp"),
           "existing path without an inner slash is not a command");
    EXPECT(!cst_slash_prefix_ok("/tmp", 4),
           "existing path gets no slash completion");
  }

  /* completion prefixes */
  EXPECT(cst_slash_prefix_ok("/", 1), "bare slash completes");
  EXPECT(cst_slash_prefix_ok("/he", 3), "command prefix completes");
  EXPECT(!cst_slash_prefix_ok("/tmp/", 5), "nested path gets no completion");
  EXPECT(!cst_slash_prefix_ok("/tmp/a", 6), "path gets no completion");
  EXPECT(!cst_slash_prefix_ok("/he x", 5), "argument position gets none");
  EXPECT(!cst_slash_prefix_ok("hi /he", 6), "mid-line gets none");

  if (nfail) {
    fprintf(stderr, "test_slash_rule: %d failed\n", nfail);
    return 1;
  }
  printf("test_slash_rule: OK\n");
  return 0;
}
