#ifndef CST_UPDATE_H
#define CST_UPDATE_H

/* Version and update checks (src/update.c).
 *
 * The check answers one question — "is a newer release published?" — and
 * nothing else. It never downloads and never replaces a binary: see the
 * comment at the top of the implementation for why that split is deliberate.
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  char current[32]; /* the running version (CST_VERSION) */
  char latest[64];  /* the published tag, e.g. "v1.2.0" ("" on failure) */
  char page[256];   /* where a person can read about / get it */
  char url[480];    /* the API endpoint that was queried */
  int newer;        /* 1 when latest > current */
  char error[160];  /* why the check failed; "" on success */
} cst_update_t;

/** Query the release API and fill *out. Returns 0 when the answer is
 *  trustworthy (with *out->newer as the verdict), -1 with a reason in
 *  out->error. Blocks for at most `timeout_ms` (<=0 means the default). */
int cst_update_check(cst_update_t *out, int timeout_ms);

/** 1 when version `a` is newer than `b` ("v1.2.0" vs "1.1.1"). Exposed for
 *  the tests: the comparison is the only part with an interesting edge. */
int cst_update_newer(const char *a, const char *b);

/** The release API URL the check would use, into `out`. Returns its length,
 *  or 0 when it does not fit. */
size_t cst_update_check_url(char *out, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif
