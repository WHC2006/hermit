#ifndef CST_SLASH_RULE_H
#define CST_SLASH_RULE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* True when line starts with a slash command name rather than an absolute
 * path: the command token may contain only command characters (letters,
 * digits, '-', '_' or non-ASCII), no further '/', and must not already name
 * an existing file under '/'. */
int cst_line_is_slash_command(const char *line);

/* True when the bytes before cur in line are a slash-command prefix worth
 * completing (again excluding anything that looks like or names a path). */
int cst_slash_prefix_ok(const char *line, size_t cur);

#ifdef __cplusplus
}
#endif

#endif
