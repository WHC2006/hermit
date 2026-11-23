/* The Lua runtime behind a forged app.
 *
 * What is checked here is the contract the renderer relies on, not Lua
 * itself: the state goes in as `state`, the return value comes out as JSON,
 * a failure is a message rather than a crash, and nothing a spec can write
 * reaches the machine it runs on.
 *
 * The sandbox assertions matter as much as the arithmetic ones. A forged app
 * runs a spec written by an agent, and the whole argument for installing one
 * is that it cannot do worse than paint a screen — so `os`, `io` and
 * `require` being gone is a test, not a comment.
 */
#define _POSIX_C_SOURCE 200809L

#include "forge_lua.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int nfail;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

/** Run a chunk and require success; return its JSON (caller frees). */
static char *run_ok(const char *state_json, const char *code) {
  char *out = NULL;
  int rc = cst_forge_lua_run(state_json, code, &out);
  EXPECT(rc == 0, code);
  if (rc != 0) {
    fprintf(stderr, "      said: %s\n", out ? out : "(null)");
    free(out);
    return NULL;
  }
  return out;
}

/** Run a chunk and require failure; return the message (caller frees). */
static char *run_err(const char *state_json, const char *code) {
  char *out = NULL;
  int rc = cst_forge_lua_run(state_json, code, &out);
  EXPECT(rc != 0, code);
  EXPECT(out != NULL, "an error still fills out");
  return out;
}

static void expect_json(const char *state_json, const char *code,
                        const char *want) {
  char *got = run_ok(state_json, code);
  if (!got) return;
  if (strcmp(got, want) != 0) {
    fprintf(stderr, "FAIL %s:%d: %s\n      want %s\n      got  %s\n",
            __FILE__, __LINE__, code, want, got);
    nfail++;
  }
  free(got);
}

/* ── the value that comes back ──────────────────────────────────────── */

static void test_values(void) {
  /* Scalars, so the state key can be a number, a boolean or a string rather
   * than only ever text. */
  expect_json(NULL, "return 1+1", "2");
  expect_json(NULL, "return 7 / 2", "3.5");
  expect_json(NULL, "return true", "true");
  expect_json(NULL, "return nil", "null");
  expect_json(NULL, "return 'hi'", "\"hi\"");
  expect_json(NULL, "return 1 == 1", "true");
  /* A chunk with no return statement is a null, not an error: a spec that
   * only wants side effects (there are none) still runs. */
  expect_json(NULL, "local x = 1", "null");
  expect_json(NULL, "return 2^10", "1024");
  expect_json(NULL, "return math.floor(-3.5)", "-4");
  expect_json(NULL, "return string.format('%d%%', 50)", "\"50%\"");
  expect_json(NULL, "return #'hello'", "5");
}

/* ── tables ─────────────────────────────────────────────────────────── */

/** A table's member order is whatever Lua's hash chose, so the two-object
 *  cases are compared as sets of members rather than as strings. */
static void expect_members(const char *code, const char *const *want, int n) {
  char *got = run_ok(NULL, code);
  if (!got) return;
  if (got[0] != '{') {
    fprintf(stderr, "FAIL %s: not an object: %s\n", code, got);
    nfail++;
    free(got);
    return;
  }
  for (int i = 0; i < n; i++) {
    if (!strstr(got, want[i])) {
      fprintf(stderr, "FAIL %s: missing %s in %s\n", code, want[i], got);
      nfail++;
    }
  }
  /* And nothing but the members asked for: a count of colons is a cheap way
   * to see that nothing extra was written. */
  int cols = 0;
  for (const char *p = got; *p; p++) cols += *p == ':';
  if (cols != n) {
    fprintf(stderr, "FAIL %s: %d members, want %d: %s\n", code, cols, n, got);
    nfail++;
  }
  free(got);
}

static void test_tables(void) {
  /* A keyed table is the "compute these state keys" shape. */
  {
    static const char *const want[] = {"\"a\":1", "\"b\":\"two\""};
    expect_members("return {a = 1, b = 'two'}", want, 2);
  }
  /* A sequence is a JSON array — the shape a list node renders. */
  expect_json(NULL, "return {10, 20, 30}", "[10,20,30]");
  expect_json(NULL, "return {}", "{}");
  expect_json(NULL, "return {1, 'a', true}", "[1,\"a\",true]");
  /* Nested, because a row of a list is usually an object. */
  expect_json(NULL, "return {rows = {{n = 1}, {n = 2}}}",
              "{\"rows\":[{\"n\":1},{\"n\":2}]}");
  /* A table with a hole in it is not a sequence; it must not serialize as
   * [1,null,3] — that would silently invent a row. */
  {
    static const char *const want[] = {"\"1\":\"a\"", "\"3\":\"c\""};
    expect_members("local t = {} t[1] = 'a' t[3] = 'c' return t", want, 2);
  }
  /* A key that is not a string or an integer cannot be a JSON object key,
   * but the value still has to come out rather than abort the serialisation. */
  expect_json(NULL, "return {[1.5] = 'x'}", "{\"?\":\"x\"}");
  /* Lua orders nothing, so a numeric-keyed object is compared as a set. */
  {
    static const char *const want[] = {"\"0\":\"z\"", "\"2\":\"y\""};
    expect_members("return {[0] = 'z', [2] = 'y'}", want, 2);
  }
}

/* ── the state channel ──────────────────────────────────────────────── */

static void test_state(void) {
  expect_json("{\"n\":41}", "return state.n + 1", "42");
  expect_json("{\"name\":\"whc\"}", "return 'hi ' .. state.name", "\"hi whc\"");
  expect_json("{\"total\":10,\"used\":4}", "return state.total - state.used",
              "6");
  expect_json("{\"items\":[1,2,3]}",
              "local s = 0 for _, v in ipairs(state.items) do s = s + v end "
              "return s",
              "6");
  expect_json("{\"flags\":{\"a\":true}}", "return state.flags.a", "true");
  /* A key that is absent is nil, not an error: a spec reads an optional
   * field without a guard. */
  expect_json("{}", "return state.missing", "null");
  /* Reading the state must not mutate it for the next chunk: every run gets
   * a fresh interpreter and a fresh copy. */
  expect_json("{\"n\":1}",
              "state.n = 99 local t = 0 for k in pairs(state) do t = t + 1 end "
              "return t",
              "1");
  /* And the caller's JSON is untouched: the state is copied in, not
   * shared. */
  {
    const char *js = "{\"n\":1}";
    expect_json(js, "state.n = 5 return state.n", "5");
    expect_json(js, "return state.n", "1");
  }
  /* Chinese in the state, which is what a forged app's labels are. */
  expect_json("{\"label\":\"计时器\"}", "return state.label", "\"\\u8ba1\\u65f6\\u5668\"");
}

/* ── JSON escaping ──────────────────────────────────────────────────── */

static void test_escaping(void) {
  expect_json(NULL, "return 'a\\\"b'", "\"a\\\"b\"");
  expect_json(NULL, "return 'a\\\\b'", "\"a\\\\b\"");
  expect_json(NULL, "return 'a\\nb'", "\"a\\nb\"");
  expect_json(NULL, "return 'a\\tb'", "\"a\\tb\"");
  /* Control characters an app might build from a byte: \u0001 must not end
   * up raw in the JSON, or the Java reader rejects the whole document. */
  expect_json(NULL, "return string.char(1)", "\"\\u0001\"");
  /* Chinese out, and as a surrogate-free \u escape: JNI's modified UTF-8
   * cannot carry the four-byte forms, and the Java reader wants the
   * escapes anyway. */
  expect_json(NULL, "return '计'", "\"\\u8ba1\"");
  /* An astral code point becomes a surrogate *pair*, which is the only way
   * JSON spells it. */
  expect_json(NULL, "return utf8.char(0x1F600)",
              "\"\\ud83d\\ude00\"");
  /* A lone continuation byte is not text; it must still produce valid JSON. */
  expect_json(NULL, "return string.char(0x80)", "\"\\ufffd\"");
  /* A NUL inside a Lua string: JSON cannot hold a raw NUL, and the length
   * is from Lua rather than strlen, so it must be escaped, not truncated. */
  expect_json(NULL, "return 'a' .. string.char(0) .. 'b'", "\"a\\u0000b\"");
}

/* ── errors ─────────────────────────────────────────────────────────── */

static void test_errors(void) {
  /* Lua's own wording changes between versions, so only the fact that a
   * message names the position of the failure is asserted. */
  char *e = run_err(NULL, "return (");
  EXPECT(e && e[0] != 0 && strstr(e, "1:") != NULL,
         "a syntax error is reported with a position");
  free(e);

  e = run_err(NULL, "error('boom')");
  EXPECT(e && strstr(e, "boom") != NULL, "runtime error is reported");
  free(e);

  e = run_err(NULL, "local x = nil return x.y");
  EXPECT(e && strstr(e, "nil") != NULL, "indexing nil is reported");
  free(e);

  /* The budget: an infinite loop has to be stopped, not waited out. This is
   * the assertion that keeps a bad spec from hanging the UI thread. */
  e = run_err(NULL, "while true do end");
  EXPECT(e && strstr(e, "budget") != NULL, "the step budget stops a loop");
  free(e);

  /* A long-but-finite computation must still finish: the budget is a hang
   * guard, not a performance limit, and a spec summing a few thousand rows
   * is exactly what the action is for. */
  {
    char *ok = run_ok(NULL,
                      "local s = 0 for i = 1, 20000 do s = s + i end return s");
    if (ok) {
      EXPECT(strcmp(ok, "200010000") == 0, "a 20k-iteration loop completes");
      free(ok);
    }
  }

  /* A deep recursion is the other way to run a long time; Lua's own stack
   * check catches it first, and either message is fine as long as it is a
   * message. */
  e = run_err(NULL, "local function f() return f() end return f()");
  EXPECT(e != NULL && e[0] != 0, "runaway recursion is reported");
  free(e);

  /* No code at all is a failure the caller can render, not a crash. */
  e = run_err(NULL, NULL);
  free(e);
}

/* ── the sandbox ────────────────────────────────────────────────────── */

static void test_sandbox(void) {
  /* Each of these is a capability a forged app must not have. `nil` here
   * means the global is gone, which is the whole sandbox. */
  static const char *const GONE[] = {"os",     "io",    "package", "debug",
                                     "dofile", "loadfile", "require",
                                     "collectgarbage"};
  for (size_t i = 0; i < sizeof(GONE) / sizeof(GONE[0]); i++) {
    char code[128];
    snprintf(code, sizeof(code), "return %s == nil", GONE[i]);
    expect_json(NULL, code, "true");
  }
  /* Calling one of them is a runtime error, not a silent success. */
  char *e = run_err(NULL, "return io.open('/etc/passwd')");
  EXPECT(e && strstr(e, "nil") != NULL, "io is not callable");
  free(e);

  e = run_err(NULL, "return os.time()");
  free(e);

  /* The pure library is still there: a spec needs string, math, table and
   * utf8, and none of them reach the machine. */
  expect_json(NULL, "return string.upper('a')", "\"A\"");
  expect_json(NULL, "return type(table.concat)", "\"function\"");
  expect_json(NULL, "return type(math.max)", "\"function\"");
  expect_json(NULL, "return type(utf8.len)", "\"function\"");
  expect_json(NULL, "return type(coroutine.create)", "\"function\"");

  /* load() compiles a string into a function. It has no way out of the
   * sandbox (the environment is inherited), so it stays — and it must stay
   * working, because a spec using it is not an attack. */
  expect_json(NULL, "return load('return 1+1')()", "2");
}

/* ── invalid input from the caller ──────────────────────────────────── */

static void test_bad_state(void) {
  /* A state that is not JSON is an empty table, not a failed run: the app's
   * own map is the authority, and losing a script over it would be worse. */
  expect_json("not json at all", "return type(state)", "\"table\"");
  expect_json("{\"a\":", "return type(state)", "\"table\"");
  expect_json("", "return type(state)", "\"table\"");
  expect_json(NULL, "return type(state)", "\"table\"");
  /* Truncated-but-started is the case the reader has to survive without
   * leaving the Lua stack uneven. */
  expect_json("{\"a\":[1,2", "return 1", "1");
  expect_json("[[[[[[[[", "return 1", "1");
  /* A number as the state: still a table, because the contract says the
   * chunk always gets one. */
  expect_json("42", "return type(state)", "\"table\"");
}

int main(void) {
  test_values();
  test_tables();
  test_state();
  test_escaping();
  test_errors();
  test_sandbox();
  test_bad_state();
  if (nfail) {
    fprintf(stderr, "%d failure(s)\n", nfail);
    return 1;
  }
  printf("test_forge_lua: ok\n");
  return 0;
}
