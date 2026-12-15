#ifndef CST_TOML_H
#define CST_TOML_H

/* Focused TOML → cJSON converter for Hermit's providers.toml.
 *
 * Supports the subset used by the providers table:
 *   - # comments, blank lines
 *   - [providers.name] tables and dotted keys under them
 *   - [[models]] array-of-tables
 *   - strings (basic "..." with \\ \" \n \t \r), booleans, integers, floats
 *   - arrays of the above scalars
 *   - inline tables { k = v, ... } (used for price = { ... })
 *
 * Not a general TOML 1.0 library: no dates, no multiline strings, no
 * dotted keys outside tables, no [[a.b]] nesting beyond one level. */

#include "cJSON.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Parse text into a newly allocated cJSON object, or NULL with err filled. */
cJSON *cst_toml_parse(const char *text, char *err, size_t err_sz);

/* 1 when the first non-space character is '{': provider docs are objects.
 * A leading '[' is treated as TOML ([providers.x] / [[models]]). */
int cst_text_looks_json(const char *text);

#ifdef __cplusplus
}
#endif

#endif
