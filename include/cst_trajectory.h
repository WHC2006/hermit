#ifndef CST_TRAJECTORY_H
#define CST_TRAJECTORY_H

#include "cst_agent.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Read-only projection of a session transcript (+ optional metrics log) into
 * the cst-webui trajectory JSON documented in docs/webui.md. The session is
 * locked internally while its messages are copied into the projection.
 * Returns a malloc'd JSON string, or NULL when out of memory / unreadable. */
char *cst_trajectory_json(cst_session_t *session, const char *session_id,
                          const char *metrics_path);

/* Same projection for a historical transcript path. Returns NULL when the
 * transcript does not exist (it never creates the file). */
char *cst_trajectory_json_path(const char *session_path, const char *session_id,
                               const char *metrics_path);

/* Default metrics file for a workspace + session id:
 * <workspace>/.agent/metrics/<id>.jsonl (honours METRICS=0 / METRICS_PATH).
 * Returns 0 when a path was written, -1 when metrics are disabled. */
int cst_trajectory_metrics_path(const char *workspace, const char *session_id,
                                char *out, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif
