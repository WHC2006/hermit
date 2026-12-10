/* "Is there a newer Hermit?" — the check behind the version chip.
 *
 * Two questions, deliberately answered separately:
 *
 *   1. What is the newest release?  GitHub's `releases/latest` JSON, which
 *      carries `tag_name` and `html_url` — all this needs. A self-hosted
 *      Gitea/Forgejo mirror works too (HERMIT_GITEA), whose API differs only
 *      in the path prefix.
 *   2. Am I newer than that?  A dotted-integer comparison on the tag. The
 *      tag is the release's own name (`v1.2.0`), the running version is
 *      cst_version.h, and both are plain MAJOR.MINOR.PATCH — a tag with
 *      anything else in it is compared as text-mostly-equal, never crash.
 *
 * The CHECK never installs. Replacing a running binary is the one operation
 * that can brick an install, and the honest split is: the engine says
 * "1.2.0 is out and here is the URL", the platform's own updater does the
 * swap (`hermit-update` on a desktop, the installer/APK on a phone). That is
 * also why this file has no download code: a half-verified download that
 * writes over the binary is worse than telling the user where to get it.
 *
 * The network call is the standard one — libcurl, the same client the
 * provider calls use — with a short timeout and no redirect following beyond
 * the default, because this runs while the UI waits.
 */
#include "cst_update.h"

#include "cst_util.h"
#include "cst_version.h"
#include "os_compat.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <curl/curl.h>

/** Where the release lives: GitHub (api.github.com) by default, or a
 *  Gitea/Forgejo instance when HERMIT_GITEA is set. HERMIT_REPO overrides
 *  the owner/name, so a fork works on either host without patching this. */
static void release_host(char *host, size_t host_sz, char *repo, size_t repo_sz,
                         int *gitea) {
  const char *h = hermit_getenv("GITEA");
  const char *r = hermit_getenv("REPO");
  snprintf(repo, repo_sz, "%s", (r && r[0]) ? r : "WHC2006/hermit");
  *gitea = (h && h[0]) ? 1 : 0;
  snprintf(host, host_sz, "%s", *gitea ? h : "https://api.github.com");
}

size_t cst_update_check_url(char *out, size_t out_sz) {
  char host[200], repo[200];
  int gitea = 0;
  release_host(host, sizeof(host), repo, sizeof(repo), &gitea);
  int k = gitea ? snprintf(out, out_sz, "%s/api/v1/repos/%s/releases/latest",
                           host, repo)
                : snprintf(out, out_sz, "%s/repos/%s/releases/latest", host,
                           repo);
  return (k > 0 && (size_t)k < out_sz) ? (size_t)k : 0;
}

/** Numeric value of `s` up to `sep`, advancing *s. Missing parts count as 0:
 *  "1.2" and "1.2.0" are the same release. */
static long grab_part(const char **s, const char *end) {
  long v = 0;
  const char *p = *s;
  while (p < end && (*p == ' ' || *p == '\t')) p++;
  while (p < end && isdigit((unsigned char)*p)) {
    if (v < 100000000L) v = v * 10 + (*p - '0');
    p++;
  }
  while (p < end && *p != '.') p++;
  if (p < end && *p == '.') p++;
  *s = p;
  return v;
}

/** 1 when `a` is a newer version than `b`. A leading `v` is skipped, and a
 *  suffix after the patch (`-rc1`, `+g1234`) is ignored: a release candidate
 *  is not "newer" for this purpose, and the tag on a real release has none. */
int cst_update_newer(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a == 'v' || *a == 'V' || *a == ' ') a++;
  while (*b == 'v' || *b == 'V' || *b == ' ') b++;
  const char *ae = a + strlen(a), *be = b + strlen(b);
  for (int i = 0; i < 3; i++) {
    long x = grab_part(&a, ae), y = grab_part(&b, be);
    if (x != y) return x > y;
  }
  return 0;
}

typedef struct {
  cst_buf_t body;
  int over;
} recv_t;

static size_t on_body(char *p, size_t sz, size_t n, void *ud) {
  recv_t *r = ud;
  size_t len = sz * n;
  if (r->over || r->body.len + len > 64 * 1024) {
    r->over = 1;
    return 0; /* abort: a release JSON is a few hundred bytes */
  }
  cst_buf_append(&r->body, p, len);
  return len;
}

/** The value of a top-level string field, escaped the way JSON escapes it.
 *  The release JSON's shape is fixed and published by the API; a real parser
 *  would be a dependency for two strings. */
static int json_string(const char *json, const char *key, char *out,
                       size_t out_sz) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char *p = strstr(json, pat);
  if (!p) return -1;
  p = strchr(p + strlen(pat), ':');
  if (!p) return -1;
  p = strchr(p, '"');
  if (!p) return -1;
  p++;
  size_t o = 0;
  while (*p && *p != '"' && o + 1 < out_sz) {
    if (*p == '\\' && p[1]) {
      p++;
      /* Only the escapes a URL or a tag can carry. */
      out[o++] = (*p == 'n') ? '\n' : (*p == 't') ? '\t' : *p;
      p++;
      continue;
    }
    out[o++] = *p++;
  }
  out[o] = 0;
  return 0;
}

int cst_update_check(cst_update_t *out, int timeout_ms) {
  if (!out) return -1;
  memset(out, 0, sizeof(*out));
  snprintf(out->current, sizeof(out->current), "%s", CST_VERSION);

  char url[480];
  if (cst_update_check_url(url, sizeof(url)) == 0) {
    snprintf(out->error, sizeof(out->error), "no release URL");
    return -1;
  }
  snprintf(out->url, sizeof(out->url), "%s", url);

  CURL *curl = curl_easy_init();
  if (!curl) {
    snprintf(out->error, sizeof(out->error), "curl init failed");
    return -1;
  }
  recv_t r;
  memset(&r, 0, sizeof(r));
  char ua[80];
  snprintf(ua, sizeof(ua), "hermit/%s", CST_VERSION);
  if (timeout_ms <= 0) timeout_ms = 6000;
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &r);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, (long)timeout_ms);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)timeout_ms);
  /* A private host may use a self-signed certificate; the check is a version
   * number, not a download, so a failure there is reported and not fatal. */
  CURLcode rc = curl_easy_perform(curl);
  long http = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
  curl_easy_cleanup(curl);

  if (rc != CURLE_OK) {
    snprintf(out->error, sizeof(out->error), "%s", curl_easy_strerror(rc));
    cst_buf_free(&r.body);
    return -1;
  }
  if (http != 200) {
    snprintf(out->error, sizeof(out->error),
             http == 404 ? "no releases published yet" : "HTTP %ld", http);
    cst_buf_free(&r.body);
    return -1;
  }
  const char *json = r.body.buf ? r.body.buf : "";
  if (json_string(json, "tag_name", out->latest, sizeof(out->latest)) != 0 ||
      !out->latest[0]) {
    snprintf(out->error, sizeof(out->error), "no tag_name in the reply");
    cst_buf_free(&r.body);
    return -1;
  }
  json_string(json, "html_url", out->page, sizeof(out->page));
  if (!out->page[0]) {
    char host[200], repo[200];
    int gitea = 0;
    release_host(host, sizeof(host), repo, sizeof(repo), &gitea);
    /* The precision tells the compiler the bound it needs: 120 + 120 + 10
     * fits page[256] with room for the NUL. */
    if (gitea)
      snprintf(out->page, sizeof(out->page), "%.120s/%.120s/releases", host,
               repo);
    else
      snprintf(out->page, sizeof(out->page),
               "https://github.com/%.120s/releases", repo);
  }
  out->newer = cst_update_newer(out->latest, out->current);
  cst_buf_free(&r.body);
  return 0;
}
