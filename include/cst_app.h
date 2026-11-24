#ifndef CST_APP_H
#define CST_APP_H

/* The app window (--app): the engine and the web/ front end in a native
 * window instead of a browser tab. Linux uses WebKitGTK 2, Windows uses
 * WebView2, Android has the JNI shell in app/android. A build without the
 * toolkit compiles the stub, so callers never need an #ifdef. */

#include "cst_agent.h"
#include "cst_webui.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 1 when this build can open a window, 0 when it compiled the stub. */
int cst_app_window_available(void);

/* Run the window until the user closes it. Owns its own cst_webui_ctx_t
 * (opened with cst_webui_open and served with cst_webui_serve_begin), and
 * stops it on the way out; the agent belongs to the caller and is untouched.
 * Returns 0 on a normal close, non-zero when the window could not open. */
int cst_app_run(cst_agent_t *agent, const cst_webui_opts_t *opts);

#ifdef __cplusplus
}
#endif

#endif /* CST_APP_H */
