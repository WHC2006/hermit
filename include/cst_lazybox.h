#ifndef CST_LAZYBOX_H
#define CST_LAZYBOX_H

#include "os_compat.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* hermit --lazybox-sh … → lb_dispatch_main as multicall `sh`. */
int hermit_lazybox_dispatch(int argc, char **argv);

/* Full path of this binary for PTY slave / self-exec. -1 if unavailable. */
int hermit_lazybox_self_path(char *out, size_t out_sz);

/* Non-interactive `sh -c` via embedded lazybox (fork+capture when linked).
 * Honours the same timeout, cancel, output cap, and leftover-child rules
 * as os_run_capture_ex. Returns 0 on success filling r; -1 when embed is
 * unavailable. */
int hermit_lazybox_run_c(const char *cwd, const char *cmd, size_t max_out,
                         os_run_result_t *r);

#ifdef __cplusplus
}
#endif

#endif
