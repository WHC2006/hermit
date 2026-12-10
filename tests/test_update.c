/* Versions and release checks: the comparison, the URL and the request body.
 *
 * The interesting part is `cst_update_newer`, because it decides whether a
 * person is told "an update is available": a wrong answer there is a wrong
 * instruction, in one direction or the other. The cases below are the ones
 * a release tag actually takes — the `v` prefix, a missing part, a suffix —
 * plus the shapes that must never crash (empty, NULL, garbage).
 *
 * The network call is not exercised: it needs a live host, and the code that
 * parses the reply is the same parser the rest of the engine uses for JSON
 * bodies (cJSON in other files; here two strings out of a fixed shape). What
 * is checked here is everything that runs before and after the request.
 */
#define _POSIX_C_SOURCE 200809L

#include "cst_test_util.h"
#include "cst_update.h"
#include "cst_version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int nfail;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

/* `want` is 1 when a > b. The pair must never be "newer" in both
 * directions — that is what an `is newer` written as `a != b` gets wrong —
 * and equal versions are newer in neither. A "not newer" is not proof of
 * equality, so no symmetry is asserted for want=0. */
static void cmp(const char *a, const char *b, int want, const char *what) {
  int got = cst_update_newer(a, b);
  if (got != want) {
    fprintf(stderr, "FAIL %s: newer(%s, %s) = %d, want %d\n", what, a, b, got,
            want);
    nfail++;
    return;
  }
  int back = cst_update_newer(b, a);
  if (want && back) {
    fprintf(stderr, "FAIL %s: newer(%s, %s) and newer(%s, %s) both true\n",
            what, a, b, b, a);
    nfail++;
  }
}

static void test_compare(void) {
  /* the release that this build is: 1.2.0 */
  cmp("v1.2.0", "1.2.0", 0, "the v prefix is not a version");
  cmp("1.2.0", "v1.2.0", 0, "and it does not matter which side has it");
  cmp("V1.2.0", "1.2.0", 0, "upper case too");

  /* each part, alone */
  cmp("1.3.0", "1.2.0", 1, "minor bump");
  cmp("1.2.1", "1.2.0", 1, "patch bump");
  cmp("2.0.0", "1.9.9", 1, "major beats everything below it");
  cmp("1.1.9", "1.2.0", 0, "a lower minor is older whatever the patch");

  /* numeric, not lexical: "10" must beat "9" */
  cmp("1.10.0", "1.9.0", 1, "minor is a number");
  cmp("1.2.10", "1.2.9", 1, "patch is a number");
  cmp("10.0.0", "9.9.9", 1, "major is a number");

  /* a missing part is zero, so "1.2" is the same release as "1.2.0" */
  cmp("1.2", "1.2.0", 0, "missing patch");
  cmp("1.2.1", "1.2", 1, "missing patch is still beaten by a real one");
  cmp("1", "1.0.0", 0, "major alone");
  cmp("2", "1.9.9", 1, "major alone still compares");

  /* a suffix after the patch is ignored: a release candidate is not
   * "newer" for the purpose of telling someone to update */
  cmp("1.2.0-rc1", "1.2.0", 0, "rc suffix");
  cmp("1.2.0+abc123", "1.2.0", 0, "build metadata");
  cmp("1.3.0-rc1", "1.2.0", 1, "an rc of the next minor is still next");

  /* shapes that must not crash or lie */
  cmp("", "", 0, "two empty strings");
  cmp("0.0.0", "0.0.0", 0, "zeros");
  cmp("v", "v", 0, "a bare v");
  cmp("", "1.0.0", 0, "empty is not newer");
  cmp("abc", "abd", 0, "junk compares as zeros, not as text");

  /* NULL is not newer than anything, and does not read the string */
  CHECK(cst_update_newer(NULL, "1.0.0") == 0, "NULL a");
  CHECK(cst_update_newer("1.0.0", NULL) == 0, "NULL b");
  CHECK(cst_update_newer(NULL, NULL) == 0, "both NULL");

  /* The running version has to be one this simulator calls older than the
   * next one: a stale CST_VERSION would otherwise make every check say
   * "up to date" and nobody would notice. */
  CHECK(cst_update_newer(CST_VERSION, "0.0.0") == 1,
        "the running version is newer than 0.0.0");
  CHECK(cst_update_newer("99.0.0", CST_VERSION) == 1,
        "and older than 99.0.0");
  /* Not a literal "1.2.0": the assertion is that CST_VERSION is a real
   * three-part version this parser can read, not that a release was not
   * bumped. A literal here fails every version bump for no reason. */
  {
    int a = 0, b = 0, c = 0;
    CHECK(sscanf(CST_VERSION, "%d.%d.%d", &a, &b, &c) == 3,
          "this build has a three-part version");
    CHECK(a == CST_VERSION_MAJOR, "major matches the header");
    CHECK(b == CST_VERSION_MINOR, "minor matches the header");
    CHECK(c == CST_VERSION_PATCH, "patch matches the header");
  }
}

static void test_url(void) {
  char url[480];
  unsetenv("HERMIT_GITEA");
  unsetenv("HERMIT_REPO");
  unsetenv("CST_GITEA");
  unsetenv("CST_REPO");
  size_t n = cst_update_check_url(url, sizeof(url));
  CHECK(n > 0, "a default release URL");
  CHECK(n == strlen(url), "the length is the string's");
  CHECK(strncmp(url, "https://api.github.com/repos/", 29) == 0,
        "GitHub's API by default");
  CHECK(strstr(url, "WHC2006/hermit") != NULL, "the upstream repository");
  CHECK(strstr(url, "/releases/latest") != NULL, "the latest release");
  CHECK(strncmp(url, "https://", 8) == 0, "absolute, not relative");

  /* A fork on GitHub only changes the repository part. */
  setenv("HERMIT_REPO", "someone/fork", 1);
  n = cst_update_check_url(url, sizeof(url));
  CHECK(n > 0, "a repository override");
  CHECK(strstr(url, "api.github.com/repos/someone/fork/") != NULL,
        "the override is used");
  unsetenv("HERMIT_REPO");

  /* A self-hosted Gitea/Forgejo mirror does not have to patch the source:
   * an env var must actually reach both the host and the path prefix. */
  setenv("HERMIT_GITEA", "https://git.example.org", 1);
  setenv("HERMIT_REPO", "someone/fork", 1);
  n = cst_update_check_url(url, sizeof(url));
  CHECK(n > 0, "an overridden URL");
  CHECK(strstr(url, "https://git.example.org/api/v1/repos/someone/fork/") !=
            NULL,
        "both overrides are used");
  unsetenv("HERMIT_GITEA");
  unsetenv("HERMIT_REPO");

  /* A buffer that cannot hold the answer reports 0 rather than truncating
   * a URL into something that points somewhere else. */
  char tiny[8];
  CHECK(cst_update_check_url(tiny, sizeof(tiny)) == 0,
        "a buffer too small is refused");
}

/* A check that cannot reach the host still fills `current` and sets `error`:
 * the page shows the version it is running even when it cannot say whether
 * a newer one exists. */
static void test_offline(void) {
  char dir[1024];
  if (test_tmpdir(dir, sizeof(dir), "update") != 0) {
    fprintf(stderr, "cannot create a scratch directory\n");
    nfail++;
    return;
  }
  /* Point the check at a port nobody listens on; 1 s is enough for a
   * refused connection and keeps the test fast. */
  setenv("HERMIT_GITEA", "http://127.0.0.1:1", 1);
  setenv("HERMIT_REPO", "WHC/Hermit", 1);
  cst_update_t u;
  int rc = cst_update_check(&u, 1000);
  CHECK(rc != 0, "an unreachable host fails the check");
  CHECK(u.error[0] != 0, "with a reason");
  CHECK(strcmp(u.current, CST_VERSION) == 0, "the running version is filled");
  CHECK(u.latest[0] == 0, "no tag is invented");
  CHECK(u.newer == 0, "and nothing claims an update");
  CHECK(u.url[0] != 0, "the endpoint that failed is reported");
  unsetenv("HERMIT_GITEA");
  unsetenv("HERMIT_REPO");

  /* NULL is refused rather than dereferenced. */
  CHECK(cst_update_check(NULL, 0) != 0, "a NULL result is refused");

  test_rmrf(dir);
}

int main(void) {
  test_compare();
  test_url();
  test_offline();
  if (nfail) {
    fprintf(stderr, "%d check(s) failed\n", nfail);
    return 1;
  }
  printf("test_update: ok\n");
  return 0;
}
