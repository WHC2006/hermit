/* Tool + background-job card rendering: collapsed single-line summary by
 * default, transport noise (HTTP headers, wrapper JSON output/frags) stripped
 * on expansion, non-zero exit / denial flagged with an error marker, and job
 * callbacks rendered as compact collapsible cards in both languages. */
#include "cst_agent.h"
#include "cst_i18n.h"
#include "../src/tui_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int g_nocolor = 0, g_ascii = 0, g_logo_text = 0, g_utf8 = 1;

static int nfail;

static int plain_has(const char *s, const char *needle) {
  char buf[4096];
  size_t o = 0;
  size_t n = strlen(s);
  for (size_t i = 0; i < n && o + 1 < sizeof(buf);) {
    size_t sk = ansi_skip(s + i, n - i);
    if (sk) {
      i += sk;
      continue;
    }
    buf[o++] = s[i++];
  }
  buf[o] = 0;
  return strstr(buf, needle) != NULL;
}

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
    if (plain_has(dl->lines[i].text, needle))
      return 1;
  return 0;
}

static void check_block(block_kind_t kind, const char *meta, const char *title,
                        const char *body_in, int details_all,
                        const char *want_head, const char *want_body,
                        const char *forbid, int want_hint) {
  static tui_t t;
  memset(&t, 0, sizeof(t));
  t.details_all = details_all;
  blocks_init(&t.hist);
  block_t *b = blocks_push(&t.hist);
  b->kind = kind;
  if (kind == BLK_TOOL) {
    snprintf(b->tool_name, sizeof(b->tool_name), "run_shell");
    block_set_title(b, title ? title : "python3 - <<'EOF' ...");
  } else {
    block_set_title(b, title ? title : "job-2-114");
  }
  snprintf(b->meta, sizeof(b->meta), "%s", meta);
  if (body_in)
    block_set_body(b, body_in, strlen(body_in));
  dlines_t dl = {0};
  build_display(&t, &dl, 100);
  if (dl.n < 1 || !plain_has(dl.lines[0].text, want_head)) {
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
  if (want_hint) {
    int found = dl.n && (plain_has(dl.lines[0].text, "▸") ||
                         plain_has(dl.lines[0].text, ">"));
    if (!found) {
      fprintf(stderr, "FAIL (%s): missing expand hint\n", meta);
      nfail++;
    }
  }
  if (dl.n < 2 || dl.lines[dl.n - 1].text[0] != 0) {
    fprintf(stderr, "FAIL spacing (%s): no trailing blank line\n", meta);
    nfail++;
  }
  dlines_free(&dl);
  blocks_free(&t.hist);
}

static void check_render(const char *meta, const char *body, int details_all,
                         const char *want_head, const char *want_body,
                         const char *forbid) {
  check_block(BLK_TOOL, meta, NULL, body, details_all, want_head, want_body,
              forbid, !details_all && forbid == NULL);
}

int main(void) {
  unsetenv("HERMIT_LANG");
  unsetenv("CST_LANG");
  cst_i18n_set("en");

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

  char jc[512];
  job_summary_clean(jc, sizeof(jc),
                    "exit=0 total 0 | drwxrwxr-x 2 whc whc 4096 .");
  check_eq(jc, "total 0\ndrwxrwxr-x 2 whc whc 4096 .", "job summary clean");
  job_summary_clean(jc, sizeof(jc), "exit=0");
  check_eq(jc, "", "job summary only exit code");
  job_summary_clean(jc, sizeof(jc), "plain summary");
  check_eq(jc, "plain summary", "job summary no exit prefix");

  check_block(BLK_JOB, "completed|0|600", "job-2-117", "hello output", 0,
              "✓ job job-2-117  completed · 0.6s", NULL, "hello output", 1);
  check_block(BLK_JOB, "completed|0|600", "job-2-117", "hello output", 1,
              "completed", "hello output", "▸", 0);
  check_block(BLK_JOB, "failed|1|2400", "job-2-119", NULL, 0,
              "✗ job job-2-119  failed exit 1", NULL, NULL, 0);
  check_block(BLK_JOB, "completed|0|0", "job-2-117", NULL, 0,
              "completed", NULL, NULL, 0);

  cst_i18n_set("zh");
  check_block(BLK_JOB, "completed|0|600", "job-2-117", "hello output", 0,
              "后台任务 job-2-117  已完成 · 0.6s", NULL, "hello output", 1);
  check_block(BLK_JOB, "failed|1|2400", "job-2-119", NULL, 0,
              "失败 exit 1", NULL, "completed", 0);
  check_render("exit=0", plain, 0, "✓ run_shell", NULL, "plain stdout");
  cst_i18n_set("en");

  if (nfail) {
    fprintf(stderr, "test_tui_tool_display: %d failures\n", nfail);
    return 1;
  }
  fprintf(stderr, "test_tui_tool_display: OK\n");
  return 0;
}
