/* Tool card rendering: collapsed single-line summary by default, transport
 * noise (HTTP headers, wrapper JSON output/frags) stripped on expansion, and
 * non-zero exit / denial flagged with an error marker. */
#include "cst_agent.h"
#include "../src/tui_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int g_nocolor = 0, g_ascii = 0, g_logo_text = 0, g_utf8 = 1;

static int nfail;

static void check_eq(const char *got, const char *want, const char *label) {
  int ok = (want == NULL) ? (got == NULL) : (got && strcmp(got, want) == 0);
  if (!ok) {
    fprintf(stderr, "FAIL %s: got [%s], want [%s]\n", label,
            got ? got : "(null)", want ? want : "(null)");
    nfail++;
  }
}

static int rendered_has(const dlines_t *dl, const char *needle) {
  for (int i = 0; i < dl->n; i++)
    if (strstr(dl->lines[i].text, needle))
      return 1;
  return 0;
}

static void check_render(const char *meta, const char *body, int details_all,
                         const char *want_head, const char *want_body,
                         const char *forbid) {
  static tui_t t;
  memset(&t, 0, sizeof(t));
  t.details_all = details_all;
  blocks_init(&t.hist);
  block_t *b = blocks_push(&t.hist);
  b->kind = BLK_TOOL;
  snprintf(b->tool_name, sizeof(b->tool_name), "run_shell");
  block_set_title(b, "python3 - <<'EOF' ...");
  snprintf(b->meta, sizeof(b->meta), "%s", meta);
  block_set_body(b, body, strlen(body));
  dlines_t dl = {0};
  build_display(&t, &dl, 100);
  if (dl.n < 1 || strstr(dl.lines[0].text, want_head) == NULL) {
    fprintf(stderr, "FAIL head (%s): got [%s], want [%s]\n", meta,
            dl.n ? dl.lines[0].text : "(none)", want_head);
    nfail++;
  }
  if (want_body && !rendered_has(&dl, want_body)) {
    fprintf(stderr, "FAIL body (%s): missing [%s]\n", meta, want_body);
    nfail++;
  }
  if (forbid && rendered_has(&dl, forbid)) {
    fprintf(stderr, "FAIL body (%s): found forbidden [%s]\n", meta, forbid);
    nfail++;
  }
  /* A blank line keeps rhythm between tool cards and the next message. */
  if (dl.n < 2 || dl.lines[dl.n - 1].text[0] != 0) {
    fprintf(stderr, "FAIL spacing (%s): no trailing blank line\n", meta);
    nfail++;
  }
  dlines_free(&dl);
  blocks_free(&t.hist);
}

int main(void) {
  const char *wrap =
      "{\"job_id\":\"job-6-730\",\"output\":\"hello from job\","
      "\"frags\":[{\"kind\":\"text\",\"text\":\"frag-one\"}]}";
  const char *http =
      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"ok\":true}";
  const char *frags = " {\"frags\":[{\"text\":\"alpha\\n\"},{\"text\":\"beta\"}]} ";
  const char *plain = "plain stdout line 1\nplain stdout line 2";

  char *c = clean_tool_body(wrap);
  check_eq(c, "hello from job", "clean wrapper output");
  free(c);
  c = clean_tool_body(http);
  check_eq(c, "{\"ok\":true}", "clean HTTP response");
  free(c);
  c = clean_tool_body(frags);
  check_eq(c, "alpha\nbeta", "clean frags array");
  free(c);
  c = clean_tool_body(plain);
  check_eq(c, NULL, "plain text untouched");
  free(c);
  c = clean_tool_body(NULL);
  check_eq(c, NULL, "NULL body");
  free(c);

  check_render("exit=0", wrap, 0, "✓ run_shell", NULL, "hello from job");
  check_render("exit=0", wrap, 1, "✓ run_shell", "hello from job", "job_id");
  check_render("done", http, 1, "✓ run_shell", "{\"ok\":true}", "HTTP/1.1");
  check_render("exit=0", frags, 1, "✓ run_shell", "alpha", "frags");
  check_render("exit=1", plain, 1, "✗ run_shell", "plain stdout line 2", NULL);
  check_render("denied", plain, 1, "✗ run_shell", "plain stdout line 1", NULL);

  if (nfail) {
    fprintf(stderr, "test_tui_tool_display: %d failures\n", nfail);
    return 1;
  }
  fprintf(stderr, "test_tui_tool_display: OK\n");
  return 0;
}
