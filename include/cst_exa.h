#ifndef CST_EXA_H
#define CST_EXA_H

/* Exa (https://exa.ai) neural web search, wired in as the preferred backend
 * of the web_search tool.
 *
 * The key is not a chat provider: it lives in the same credentials file under
 * "exa.api_key=", so it survives provider switches and never lands in
 * settings.json, the transcript or a request body. EXA_API_KEY
 * (HERMIT_/CST_ prefixed forms too) is accepted as a fallback. */

#include <stddef.h>

#include "cst_util.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Saved key, then EXA_API_KEY / HERMIT_EXA_API_KEY / CST_EXA_API_KEY.
 * Returns 0 and a non-empty key on success; *from (optional) says where it
 * came from ("saved" or the variable name). */
int cst_exa_key(char *out, size_t out_sz, const char **from);

/* Persist the key in <config>/credentials (mode 0600). 0 on success. */
int cst_exa_save_key(const char *key);
/* Forget the saved key (an environment variable, if set, still applies). */
int cst_exa_clear_key(void);

/* One live search to prove the key works: 0 when the API answered, -1 with a
 * reason in err (never containing the key) otherwise. */
int cst_exa_verify(const char *key, char *err, size_t err_sz);

/* Search and format the hit list for a model. with_text asks Exa for page
 * text (longer, costs more); highlights only otherwise. Returns 0 on
 * success; -1 with err filled on transport/HTTP/parse failure. */
int cst_exa_search(const char *key, const char *query, long count,
                   int with_text, cst_buf_t *out, char *err, size_t err_sz);

#ifdef __cplusplus
}
#endif

#endif
