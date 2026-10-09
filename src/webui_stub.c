#include "cst_agent.h"
#include "cst_webui.h"

#include <stdio.h>

#ifdef CST_NO_WEBUI
int cst_webui_run(cst_agent_t *agent, const cst_webui_opts_t *opts) {
  (void)agent;
  (void)opts;
  fprintf(stderr,
          "the WebUI was not built into this binary (CST_BUILD_WEBUI=OFF).\n"
          "Use --headless --prompt '...' or build with make CST_WEBUI=1\n");
  return 1;
}
#endif
